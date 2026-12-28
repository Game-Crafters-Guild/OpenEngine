// SplitParallelFor: the units run while the caller does other work, a busy pool leaves them all to the caller's join,
// the join waits only for a unit in progress, a cancelled run starts no unit and lets none outlive it, a unit's throw
// reaches the join, the frame thread's run counts until it ends, and a run takes no heap allocation.

#include "HeldWorkers.h"

#include "JobSystem/SplitParallelFor.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/FrameJoinedScope.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace JobSystem;

namespace GameEngine::Tests
{

namespace
{

// The units of one run: how often each one ran, and how many ran on a thread other than the test's.
struct UnitCounts
{
    explicit UnitCounts(size_t units) : Runs(units) {}

    void operator()(size_t unit)
    {
        if (std::this_thread::get_id() != Caller)
            OffCaller.fetch_add(1);
        Runs[unit].fetch_add(1);
        Ran.fetch_add(1);
    }

    bool EachRanOnce() const
    {
        for (const std::atomic<uint32_t>& runs : Runs)
            if (runs.load() != 1u)
                return false;
        return true;
    }

    std::thread::id Caller = std::this_thread::get_id();
    std::vector<std::atomic<uint32_t>> Runs;
    std::atomic<size_t> Ran{0};
    std::atomic<size_t> OffCaller{0};
};

TEST(SplitParallelFor, TheUnitsRunBeforeTheCallerJoins)
{
    WorkStealingThreadPool pool(4);
    // One unit too: the caller is busy, so a worker takes it.
    for (const size_t unitCount : {size_t{1}, size_t{200}})
    {
        UnitCounts units(unitCount);
        SplitParallelFor run;
        run.Start(&pool, unitCount, units);
        EXPECT_TRUE(run.IsPending());
        EXPECT_TRUE(HoldsBeforeHangGuard([&units, unitCount] { return units.Ran.load() == unitCount; }));

        const SplitParallelFor::JoinReport report = run.Join();
        EXPECT_FALSE(run.IsPending());
        EXPECT_EQ(report.UnitsOnCaller, 0u);
        EXPECT_TRUE(units.EachRanOnce());
        EXPECT_EQ(units.OffCaller.load(), unitCount);
    }
}

// Every worker is busy, or there is none: the join runs each unit on the caller and waits for nobody.
TEST(SplitParallelFor, ABusyPoolLeavesEveryUnitToTheJoin)
{
    constexpr size_t kUnits = 100;
    WorkStealingThreadPool pool(3);
    HeldWorkers held(pool);
    for (WorkStealingThreadPool* const forkPool : {&pool, static_cast<WorkStealingThreadPool*>(nullptr)})
    {
        UnitCounts units(kUnits);
        SplitParallelFor run;
        run.Start(forkPool, kUnits, units);
        const SplitParallelFor::JoinReport report = run.Join();
        EXPECT_EQ(report.UnitsOnCaller, kUnits);
        EXPECT_FALSE(report.Waited);
        EXPECT_TRUE(units.EachRanOnce());
        EXPECT_EQ(units.OffCaller.load(), 0u);
    }
    held.Release();
}

#if GE_DEBUG_INSTRUMENTATION
// A unit that is in progress when the caller joins is the one thing that the join waits for.
TEST(SplitParallelFor, TheJoinWaitsForAUnitInProgress)
{
    WorkStealingThreadPool pool(1);
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    const uint64_t parksBefore = WorkStealingThreadPool::GetClaimCallerParksForTests();
    auto untilTheCallerParks = [&started, &finished, parksBefore](size_t) {
        started.store(true);
        EXPECT_TRUE(HoldsBeforeHangGuard(
            [parksBefore] { return WorkStealingThreadPool::GetClaimCallerParksForTests() > parksBefore; }));
        finished.store(true);
    };
    SplitParallelFor run;
    run.Start(&pool, 1, untilTheCallerParks);
    ASSERT_TRUE(HoldsBeforeHangGuard([&started] { return started.load(); }));
    const SplitParallelFor::JoinReport report = run.Join();
    EXPECT_TRUE(finished.load());
    EXPECT_TRUE(report.Waited);
    EXPECT_EQ(report.UnitsOnCaller, 0u);
}

// The frame thread's run counts as outstanding from its start to its end, so the frame advance reports a run that
// nobody ended. Its units run with the frame-joined bit.
TEST(SplitParallelFor, AFrameThreadsRunIsOutstandingUntilItEnds)
{
    WorkStealingThreadPool pool(2);
    std::atomic<uint32_t> joinedUnits{0};
    auto countJoined = [&joinedUnits](size_t) { joinedUnits.fetch_add(Memory::Detail::IsFrameJoined() ? 1u : 0u); };
    const uint32_t before = Memory::Detail::OutstandingJoinedRuns();
    const Memory::Detail::FrameJoinedScope frame(true);
    SplitParallelFor run;
    run.Start(&pool, 16, countJoined);
    EXPECT_EQ(Memory::Detail::OutstandingJoinedRuns(), before + 1u);
    run.Join();
    EXPECT_EQ(Memory::Detail::OutstandingJoinedRuns(), before);
    EXPECT_EQ(joinedUnits.load(), 16u);

    run.Start(&pool, 16, countJoined);
    run.Cancel();
    EXPECT_EQ(Memory::Detail::OutstandingJoinedRuns(), before);
}
#endif

// A run that leaves its scope without a join starts no unit after that, also when its helpers run later.
TEST(SplitParallelFor, ADestroyedRunStartsNoUnit)
{
    WorkStealingThreadPool pool(2);
    HeldWorkers held(pool);
    std::optional<UnitCounts> units(std::in_place, 50);
    {
        SplitParallelFor run;
        run.Start(&pool, 50, *units);
    }
    EXPECT_EQ(units->Ran.load(), 0u);
    units.reset();
    held.Release();
    EXPECT_TRUE(HoldsBeforeHangGuard([&pool] { return pool.GetPendingTasksApprox() == 0; }));
}

TEST(SplitParallelFor, AUnitsThrowReachesTheJoinAndTheNextRunStarts)
{
    WorkStealingThreadPool pool(2);
    auto throwing = [](size_t unit) {
        if (unit == 3)
            throw std::runtime_error("unit three threw");
    };
    UnitCounts units(20);
    for (WorkStealingThreadPool* const forkPool : {&pool, static_cast<WorkStealingThreadPool*>(nullptr)})
    {
        SplitParallelFor run;
        run.Start(forkPool, 20, throwing);
        EXPECT_THROW(run.Join(), std::runtime_error);
        EXPECT_FALSE(run.IsPending());
        run.Start(forkPool, 20, throwing);
        EXPECT_NO_THROW(run.Cancel());
    }
    SplitParallelFor run;
    run.Start(&pool, 20, units);
    run.Join();
    EXPECT_TRUE(units.EachRanOnce());
}

TEST(SplitParallelFor, ARunTakesNoHeapAllocationOnceThePoolIsWarm)
{
    WorkStealingThreadPool pool(3);
    std::atomic<size_t> covered{0};
    auto cover = [&covered](size_t) { covered.fetch_add(1); };
    SplitParallelFor run;
    const auto forkAndJoin = [&](int runs) {
        for (int i = 0; i < runs; ++i)
        {
            run.Start(&pool, 32, cover);
            run.Join();
        }
    };
    // Each worker allocates once, when it first gives a slab back.
    forkAndJoin(2000);
    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    forkAndJoin(1000);
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_EQ(covered.load(), 3000u * 32u);
}

} // namespace

} // namespace GameEngine::Tests
