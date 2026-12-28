// The two windows of the allocation counter: what each one sees and what it must not.

#include "Memory/AllocationCountScope.h"

#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <new>
#include <thread>
#include <vector>

namespace
{
using GameEngine::Memory::AllocationCountScope;
using GameEngine::Memory::CountWindow;

constexpr std::size_t kProbeBytes = 64;

/// One counted allocation. A direct call to the replaceable function is never elided, unlike a
/// new-expression whose result the optimizer can prove unused.
void AllocateOnce()
{
    ::operator delete(::operator new(kProbeBytes));
}

/// Forks before the measurement so the pool's first-use costs, such as the forking thread's
/// tagged queue, are outside the window.
constexpr int kWarmupForks = 64;
} // namespace

// Thread B allocates while thread A's ThisThread window is open: A's count moves only for A's
// own allocations. B is started before the window opens, because starting a thread allocates on
// the starting thread.
TEST(AllocationCountScopeTests, CountsOnThreadAAreUntouchedByThreadB)
{
    constexpr int kOtherThreadAllocations = 100;
    std::atomic<bool> go{false};
    std::thread threadB(
        [&go]
        {
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int i = 0; i < kOtherThreadAllocations; ++i)
                AllocateOnce();
        });
    std::uint64_t afterOtherThread = 0;
    std::uint64_t afterOwnAllocation = 0;
    {
        const AllocationCountScope threadA(CountWindow::ThisThread);
        go.store(true, std::memory_order_release);
        threadB.join();
        afterOtherThread = threadA.Count();
        AllocateOnce();
        afterOwnAllocation = threadA.Count();
    }

    EXPECT_EQ(afterOtherThread, 0u) << "a ThisThread window counted another thread's allocations";
    EXPECT_EQ(afterOwnAllocation, 1u) << "a ThisThread window missed its own thread's allocation";
}

// A Run unit on a worker allocates once while the forking thread waits without running it: the
// forking thread's ThisThread window reads 0 and the Process window reads 1. A Process window
// that counted only its constructing thread would read 0, and every pin of a forking path
// (Query::Parallel's units, a wave's system bodies) would pass vacuously.
TEST(AllocationCountScopeTests, AnAllocationInAWorkerUnitIsCountedByTheProcessWindow)
{
    JobSystem::WorkStealingThreadPool pool(1);
    const std::thread::id forkingThread = std::this_thread::get_id();
    // Wait runs a tagged unit on the waiting thread, so each warm-up unit must finish before
    // Wait is called. Otherwise the worker can stay cold and its first-use costs land in the window.
    int warmupsOnTheWorker = 0;
    for (int i = 0; i < kWarmupForks; ++i)
    {
        std::atomic<bool> warmed{false};
        bool onTheWorker = false;
        JobSystem::JobCounter counter;
        pool.Run(
            [&warmed, &onTheWorker, forkingThread]
            {
                onTheWorker = std::this_thread::get_id() != forkingThread;
                warmed.store(true, std::memory_order_release);
            },
            counter);
        while (!warmed.load(std::memory_order_acquire))
            std::this_thread::yield();
        pool.Wait(counter);
        warmupsOnTheWorker += onTheWorker ? 1 : 0;
    }
    ASSERT_EQ(warmupsOnTheWorker, kWarmupForks) << "a warm-up unit ran on the forking thread; the worker may be cold";

    std::atomic<bool> ran{false};
    std::thread::id unitThread;
    std::uint64_t forkingThreadCount = 0;
    std::uint64_t processCount = 0;
    {
        const AllocationCountScope process(CountWindow::Process);
        const AllocationCountScope thisThread(CountWindow::ThisThread);
        JobSystem::JobCounter counter;
        pool.Run(
            [&ran, &unitThread]
            {
                unitThread = std::this_thread::get_id();
                AllocateOnce();
                ran.store(true, std::memory_order_release);
            },
            counter);
        // Not Wait yet: a waiting thread may run the unit itself, and the unit must run on the
        // worker for the windows to differ.
        while (!ran.load(std::memory_order_acquire))
            std::this_thread::yield();
        pool.Wait(counter);
        forkingThreadCount = thisThread.Count();
        processCount = process.Count();
    }

    ASSERT_NE(unitThread, forkingThread) << "the unit ran on the forking thread; the test measured nothing";
    EXPECT_EQ(forkingThreadCount, 0u) << "the fork itself allocated on the forking thread after warm-up";
    EXPECT_EQ(processCount, 1u) << "the Process window did not count exactly the worker unit's one allocation";
}

// Two Process windows that overlap each read the allocations made while they were open, not
// each other's starting point.
TEST(AllocationCountScopeTests, OverlappingProcessWindowsEachReadTheirOwnDelta)
{
    const AllocationCountScope outer(CountWindow::Process);
    AllocateOnce();
    std::uint64_t innerCount = 0;
    {
        const AllocationCountScope inner(CountWindow::Process);
        AllocateOnce();
        AllocateOnce();
        innerCount = inner.Count();
    }
    AllocateOnce();

    EXPECT_EQ(innerCount, 2u);
    EXPECT_EQ(outer.Count(), 4u);
}

// Every global operator new form reaches the counter, the aligned and nothrow forms included.
TEST(AllocationCountScopeTests, EveryOperatorNewFormIsCounted)
{
    constexpr std::align_val_t kOverAligned{128};
    const AllocationCountScope scope(CountWindow::ThisThread);
    ::operator delete(::operator new(kProbeBytes));
    ::operator delete[](::operator new[](kProbeBytes));
    ::operator delete(::operator new(kProbeBytes, std::nothrow));
    ::operator delete[](::operator new[](kProbeBytes, std::nothrow));
    ::operator delete(::operator new(kProbeBytes, kOverAligned), kOverAligned);
    ::operator delete[](::operator new[](kProbeBytes, kOverAligned), kOverAligned);
    ::operator delete(::operator new(kProbeBytes, kOverAligned, std::nothrow), kOverAligned);
    ::operator delete[](::operator new[](kProbeBytes, kOverAligned, std::nothrow), kOverAligned);

    EXPECT_EQ(scope.Count(), 8u);
}

// A request of the default std::pmr resource is counted like any other heap request, in the plain
// and the over-aligned form, and an over-aligned block has its alignment. Storage on that resource
// must not hide from a zero-allocation test. Eight plain-form blocks all pass with odds of 8^-8.
TEST(AllocationCountScopeTests, ARequestOfTheDefaultPmrResourceIsCounted)
{
    constexpr std::size_t kOverAlignment = 128;
    std::pmr::vector<int> values{std::pmr::get_default_resource()};
    std::uint64_t reserveCount = 0;
    std::uint64_t overAlignedCount = 0;
    {
        const AllocationCountScope scope(CountWindow::ThisThread);
        values.reserve(kProbeBytes);
        reserveCount = scope.Count();
    }
    std::array<void*, 8> blocks{};
    {
        const AllocationCountScope scope(CountWindow::ThisThread);
        std::pmr::memory_resource& resource = *std::pmr::get_default_resource();
        for (void*& block : blocks)
            block = resource.allocate(kProbeBytes, kOverAlignment);
        overAlignedCount = scope.Count();
    }
    for (void* block : blocks)
    {
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(block) % kOverAlignment, 0u) << "an over-aligned request took the plain form";
        std::pmr::get_default_resource()->deallocate(block, kProbeBytes, kOverAlignment);
    }

    EXPECT_EQ(reserveCount, 1u) << "a reserve on the default pmr resource was not counted";
    EXPECT_EQ(overAlignedCount, blocks.size()) << "an over-aligned request of the default pmr resource was not counted";
}
