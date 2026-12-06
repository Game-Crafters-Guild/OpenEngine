// The allocation record: the size and the asking thread of each request that a Process window
// counts, its capacity, a second arming, and requests outside a Process window.

#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Memory/Testing/ScopedAllocationRecord.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <new>
#include <thread>

namespace
{
using GameEngine::Memory::AllocationCountScope;
using GameEngine::Memory::CountWindow;
using GameEngine::Memory::Testing::ObserveAllocation;
using GameEngine::Memory::Testing::ScopedAllocationRecord;

constexpr std::uint32_t kCapacity = ScopedAllocationRecord::kCapacity;
constexpr std::size_t kFirstBytes = 1000;

/// Asks for one block of `bytes` and frees it. The observation keeps the optimizer from removing the pair.
void AskAndFree(std::size_t bytes)
{
    void* const block = ::operator new(bytes);
    ObserveAllocation(block);
    ::operator delete(block);
}

/// Thread gates for AskWhenTheWindowOpens. A thread asks only between `Open` and `Finished`, and
/// it ends only after `Closed`, so its start and its end stay outside the window.
struct AskGates
{
    std::atomic<std::size_t> Warmed{0};
    std::atomic<bool> Open{false};
    std::atomic<std::size_t> Finished{0};
    std::atomic<bool> Closed{false};
};

/// Asks for `requests` blocks of the sizes from `firstBytes` up, one byte apart, once the window opens.
void AskWhenTheWindowOpens(std::size_t firstBytes, std::uint32_t requests, AskGates& gates)
{
    AskAndFree(firstBytes);
    gates.Warmed.fetch_add(1, std::memory_order_release);
    while (!gates.Open.load(std::memory_order_acquire))
        std::this_thread::yield();
    for (std::uint32_t i = 0; i < requests; ++i)
        AskAndFree(firstBytes + i);
    gates.Finished.fetch_add(1, std::memory_order_release);
    while (!gates.Closed.load(std::memory_order_acquire))
        std::this_thread::yield();
}
} // namespace

// The record keeps the first kCapacity requests in order with their thread; the window counts the later ones.
TEST(ScopedAllocationRecordTests, ARecordKeepsTheFirstRequestsUpToItsCapacityAndCountsTheRest)
{
    constexpr std::uint32_t kPastCapacity = 4;
    const ScopedAllocationRecord record;
    std::uint64_t counted = 0;
    {
        const AllocationCountScope allocations(CountWindow::Process);
        for (std::uint32_t i = 0; i < kCapacity + kPastCapacity; ++i)
            AskAndFree(kFirstBytes + i);
        counted = allocations.Count();
    }
    EXPECT_EQ(counted, kCapacity + kPastCapacity);
    ASSERT_EQ(record.RecordedCount(), kCapacity);
    for (std::uint32_t i = 0; i < kCapacity; ++i)
    {
        EXPECT_EQ(record.At(i).Bytes, kFirstBytes + i);
        EXPECT_EQ(record.At(i).Thread, std::this_thread::get_id());
    }
}

// Threads that ask at the same time, more requests than the capacity: each recorded request is one
// that was asked, recorded once, with the thread that asked it.
TEST(ScopedAllocationRecordTests, ARecordNamesTheThreadOfEachRequestWhenThreadsAskAtOnce)
{
    constexpr std::size_t kThreads = 4;
    constexpr std::uint32_t kRequestsPerThread = 6;
    constexpr std::size_t kThreadStride = 100;
    AskGates gates;
    std::array<std::thread, kThreads> threads;
    std::array<std::thread::id, kThreads> threadIds;
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads[t] = std::thread(AskWhenTheWindowOpens, kFirstBytes + t * kThreadStride, kRequestsPerThread,
                                 std::ref(gates));
        threadIds[t] = threads[t].get_id();
    }
    while (gates.Warmed.load(std::memory_order_acquire) < kThreads)
        std::this_thread::yield();

    const ScopedAllocationRecord record;
    std::uint64_t counted = 0;
    {
        const AllocationCountScope allocations(CountWindow::Process);
        gates.Open.store(true, std::memory_order_release);
        while (gates.Finished.load(std::memory_order_acquire) < kThreads)
            std::this_thread::yield();
        counted = allocations.Count();
    }
    gates.Closed.store(true, std::memory_order_release);
    for (std::thread& thread : threads)
        thread.join();

    EXPECT_EQ(counted, kThreads * kRequestsPerThread);
    ASSERT_EQ(record.RecordedCount(), kCapacity);
    std::array<bool, kThreads * kRequestsPerThread> recorded{};
    for (std::uint32_t i = 0; i < kCapacity; ++i)
    {
        const ScopedAllocationRecord::Request request = record.At(i);
        ASSERT_GE(request.Bytes, kFirstBytes) << "record " << i;
        const std::size_t thread = (request.Bytes - kFirstBytes) / kThreadStride;
        const std::size_t ask = (request.Bytes - kFirstBytes) % kThreadStride;
        ASSERT_LT(thread, kThreads) << "record " << i << ": " << request.Bytes << " bytes";
        ASSERT_LT(ask, kRequestsPerThread) << "record " << i << ": " << request.Bytes << " bytes";
        EXPECT_FALSE(recorded[thread * kRequestsPerThread + ask]) << request.Bytes << " bytes recorded twice";
        recorded[thread * kRequestsPerThread + ask] = true;
        EXPECT_EQ(request.Thread, threadIds[thread]) << "record " << i << ": " << request.Bytes << " bytes";
    }
}

// A new record starts empty: what an earlier arming recorded is gone.
TEST(ScopedAllocationRecordTests, ArmingAgainClearsTheEarlierRecord)
{
    std::uint32_t firstRecorded = 0;
    {
        const ScopedAllocationRecord first;
        {
            const AllocationCountScope allocations(CountWindow::Process);
            AskAndFree(kFirstBytes);
        }
        firstRecorded = first.RecordedCount();
    }
    const ScopedAllocationRecord second;
    EXPECT_EQ(firstRecorded, 1u);
    EXPECT_EQ(second.RecordedCount(), 0u);
}

// The record follows Process windows only: a request with no window, or in a ThisThread window, is not recorded.
TEST(ScopedAllocationRecordTests, NothingIsRecordedOutsideAProcessWindow)
{
    const ScopedAllocationRecord record;
    AskAndFree(kFirstBytes);
    std::uint64_t counted = 0;
    {
        const AllocationCountScope allocations(CountWindow::ThisThread);
        AskAndFree(kFirstBytes + 1);
        counted = allocations.Count();
    }
    EXPECT_EQ(counted, 1u);
    EXPECT_EQ(record.RecordedCount(), 0u);
}
