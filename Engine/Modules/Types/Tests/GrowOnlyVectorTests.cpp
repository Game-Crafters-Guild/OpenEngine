#include "Types/GrowOnlyVector.h"

#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/ScopedAllocationHold.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using GameEngine::GrowOnlyVector;
using GameEngine::Memory::AllocationCountScope;
using GameEngine::Memory::CountWindow;
using GameEngine::Memory::Testing::ScopedAllocationHold;

namespace
{
struct AskedToThrow
{
};

// Records the address it is built at, and throws when asked.
struct ThrowsWhenAsked
{
    ThrowsWhenAsked(int value, bool shouldThrow, const void** builtAt) : Value(value)
    {
        *builtAt = this;
        if (shouldThrow)
            throw AskedToThrow{};
    }
    int Value;
};

struct CountedLife
{
    explicit CountedLife(int* destroyed) : Destroyed(destroyed) {}
    ~CountedLife() { ++*Destroyed; }
    int* Destroyed;
};

// One reader's pass: every element below the Size() it read holds index * 7.
std::int64_t CountWrongElements(const GrowOnlyVector<std::uint64_t>& values)
{
    const std::size_t count = values.Size();
    std::int64_t wrong = 0;
    for (std::size_t index = count > 64 ? count - 64 : 0; index < count; ++index)
    {
        const std::uint64_t* value = values.At(index);
        wrong += (value == nullptr || *value != index * 7) ? 1 : 0;
    }
    return wrong;
}

// One reader thread: makes passes until the appender stops it, and adds up the wrong elements and the passes.
void ReadUntilAppendsEnd(const GrowOnlyVector<std::uint64_t>& values, std::latch& start,
                         const std::atomic<bool>& appending, std::atomic<std::int64_t>& wrong,
                         std::atomic<std::int64_t>& passes)
{
    start.arrive_and_wait();
    while (appending.load(std::memory_order_acquire))
    {
        wrong.fetch_add(CountWrongElements(values), std::memory_order_relaxed);
        passes.fetch_add(1, std::memory_order_relaxed);
    }
}
} // namespace

// Indexes, values and addresses stay as appended across many blocks.
TEST(GrowOnlyVector, ElementsKeepTheirIndexAndAddressAcrossBlocks)
{
    GrowOnlyVector<std::uint64_t> values;
    std::vector<const std::uint64_t*> addresses;
    for (std::uint64_t value = 0; value < 5000; ++value)
        addresses.push_back(&values.EmplaceBack(value * 3));

    ASSERT_EQ(values.Size(), 5000u);
    for (std::size_t index = 0; index < addresses.size(); ++index)
    {
        ASSERT_EQ(values.At(index), addresses[index]) << "index " << index;
        ASSERT_EQ(*values.At(index), index * 3) << "index " << index;
    }
}

// At is null at and past Size(), also inside a block that holds slots not yet appended.
TEST(GrowOnlyVector, AtIsNullAtAndPastSize)
{
    GrowOnlyVector<std::uint64_t> values;
    EXPECT_EQ(values.At(0), nullptr);
    for (std::uint64_t value = 0; value < 5; ++value)
        values.EmplaceBack(value);

    const GrowOnlyVector<std::uint64_t>& readOnly = values;
    EXPECT_NE(values.At(4), nullptr);
    EXPECT_EQ(values.At(5), nullptr);
    EXPECT_EQ(readOnly.At(5), nullptr);
    EXPECT_EQ(values.At(6), nullptr);
    EXPECT_EQ(readOnly.At(SIZE_MAX), nullptr);
}

// The vector destroys each element it constructed, once.
TEST(GrowOnlyVector, DestroysEachElementOnce)
{
    int destroyed = 0;
    {
        GrowOnlyVector<CountedLife> lives;
        for (int i = 0; i < 100; ++i)
            lives.EmplaceBack(&destroyed);
        EXPECT_EQ(destroyed, 0);
    }
    EXPECT_EQ(destroyed, 100);
}

// Reserve allocates the blocks of its count and constructs nothing; the appends up to the count allocate nothing.
TEST(GrowOnlyVector, ReserveAllocatesTheBlocksSoTheAppendsUpToItsCountAllocateNothing)
{
    constexpr std::size_t kCount = 5000;
    GrowOnlyVector<std::uint64_t> values;
    values.Reserve(kCount);
    EXPECT_EQ(values.Size(), 0u);
    EXPECT_EQ(values.At(0), nullptr);

    AllocationCountScope allocations(CountWindow::ThisThread);
    for (std::uint64_t value = 0; value < kCount; ++value)
        values.EmplaceBack(value);
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_EQ(values.Size(), kCount);
}

// A Reserve past what all blocks hold throws std::length_error and leaves the elements as they were.
TEST(GrowOnlyVector, ReservePastWhatAllBlocksHoldThrowsLengthError)
{
    GrowOnlyVector<std::uint64_t> values;
    for (std::uint64_t value = 0; value < 3; ++value)
        values.EmplaceBack(value);

    EXPECT_THROW(values.Reserve(SIZE_MAX), std::length_error);
    ASSERT_EQ(values.Size(), 3u);
    EXPECT_EQ(*values.At(2), 2u);
    values.EmplaceBack(std::uint64_t{3});
    EXPECT_EQ(values.Size(), 4u);
}

// GrowTo appends value-initialized elements up to its count, keeps the elements before them, and never shrinks.
TEST(GrowOnlyVector, GrowToAppendsValueInitializedElementsUpToItsCount)
{
    GrowOnlyVector<std::uint64_t> values;
    for (std::uint64_t value = 1; value <= 3; ++value)
        values.EmplaceBack(value * 11);
    const std::uint64_t* first = values.At(0);

    values.GrowTo(40);
    ASSERT_EQ(values.Size(), 40u);
    EXPECT_EQ(values.At(0), first);
    for (std::size_t index = 0; index < 3; ++index)
        EXPECT_EQ(*values.At(index), (index + 1) * 11) << "index " << index;
    for (std::size_t index = 3; index < 40; ++index)
        EXPECT_EQ(*values.At(index), 0u) << "index " << index;

    values.GrowTo(10);
    EXPECT_EQ(values.Size(), 40u);
}

// Clear destroys each element once and keeps the blocks: the next appends take the old addresses and allocate nothing.
TEST(GrowOnlyVector, ClearDestroysEachElementOnceAndKeepsTheBlocks)
{
    constexpr int kCount = 100;
    int destroyed = 0;
    {
        GrowOnlyVector<CountedLife> lives;
        std::vector<const CountedLife*> addresses;
        for (int i = 0; i < kCount; ++i)
            addresses.push_back(&lives.EmplaceBack(&destroyed));

        lives.Clear();
        EXPECT_EQ(destroyed, kCount);
        EXPECT_EQ(lives.Size(), 0u);
        EXPECT_EQ(lives.At(0), nullptr);

        AllocationCountScope allocations(CountWindow::ThisThread);
        for (int i = 0; i < kCount; ++i)
            EXPECT_EQ(&lives.EmplaceBack(&destroyed), addresses[static_cast<std::size_t>(i)]) << "index " << i;
        EXPECT_EQ(allocations.Count(), 0u);
    }
    EXPECT_EQ(destroyed, 2 * kCount);
}

// A constructor that throws at a block's first slot counts nothing, and the next append builds in that block.
// Where GE_DEBUG_INSTRUMENTATION is 1, the next append also shows that the throw ended the serial-use check.
TEST(GrowOnlyVector, AThrowAtABlocksFirstSlotLeavesTheBlockForTheNextAppend)
{
    GrowOnlyVector<ThrowsWhenAsked> values;
    const void* builtAt = nullptr;
    for (const std::size_t firstSlot : {std::size_t{0}, std::size_t{16}})
    {
        while (values.Size() < firstSlot)
            values.EmplaceBack(static_cast<int>(values.Size()), false, &builtAt);
        EXPECT_THROW(values.EmplaceBack(-1, true, &builtAt), AskedToThrow);
        const void* thrownAt = builtAt;
        EXPECT_EQ(values.Size(), firstSlot);
        EXPECT_EQ(values.At(firstSlot), nullptr);

        AllocationCountScope allocations(CountWindow::ThisThread);
        const ThrowsWhenAsked& added = values.EmplaceBack(static_cast<int>(firstSlot), false, &builtAt);
        EXPECT_EQ(allocations.Count(), 0u) << "slot " << firstSlot;
        EXPECT_EQ(static_cast<const void*>(&added), thrownAt) << "slot " << firstSlot;
    }
    ASSERT_EQ(values.Size(), 17u);
    for (std::size_t index = 0; index < values.Size(); ++index)
        EXPECT_EQ(values.At(index)->Value, static_cast<int>(index)) << "index " << index;
}

// Readers call At below Size() with no lock while one thread appends.
TEST(GrowOnlyVector, ReadersIndexBelowSizeWhileOneThreadAppends)
{
    constexpr int kReaders = 3;
    GrowOnlyVector<std::uint64_t> values;
    std::latch start(kReaders + 1);
    std::atomic<bool> appending{true};
    std::atomic<std::int64_t> wrong{0};
    std::atomic<std::int64_t> passes{0};
    std::vector<std::thread> readers;
    for (int reader = 0; reader < kReaders; ++reader)
        readers.emplace_back([&] { ReadUntilAppendsEnd(values, start, appending, wrong, passes); });
    start.arrive_and_wait();
    for (std::uint64_t index = 0; index < 200000; ++index)
        values.EmplaceBack(index * 7);
    // A reader that a loaded machine held off for every append still makes its pass before the stop.
    while (passes.load(std::memory_order_relaxed) == 0)
        std::this_thread::yield();
    appending.store(false, std::memory_order_release);
    for (std::thread& thread : readers)
        thread.join();

    RecordProperty("readerPasses", std::to_string(passes.load()));
    EXPECT_GT(passes.load(), 0);
    EXPECT_EQ(wrong.load(), 0);
    EXPECT_EQ(values.Size(), 200000u);
}

#if GTEST_HAS_DEATH_TEST && GE_DEBUG_INSTRUMENTATION && !defined(NDEBUG)
namespace
{
// Its constructor appends to the vector that builds it: a second EmplaceBack starts inside the first.
struct AppendsWhileBuilt
{
    explicit AppendsWhileBuilt(GrowOnlyVector<AppendsWhileBuilt>* owner)
    {
        if (owner != nullptr)
            owner->EmplaceBack(nullptr);
    }
};
} // namespace

// An EmplaceBack that starts while another runs asserts with the serial-use report.
TEST(GrowOnlyVectorDeathTest, AnAppendThatStartsWhileAnotherRunsAsserts)
{
    EXPECT_DEATH(
        {
            GrowOnlyVector<AppendsWhileBuilt> values;
            values.EmplaceBack(&values);
        },
        "two uses of this GrowOnlyVector's writer overlapped");
}

// Thread 1 is parked inside EmplaceBack's first block allocation; an append from thread 2 meanwhile
// is the overlap the serial-use report names.
TEST(GrowOnlyVectorDeathTest, AnAppendFromAnotherThreadDuringABlockAllocationAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            GrowOnlyVector<int> values;
            std::atomic<ScopedAllocationHold*> published{nullptr};
            std::thread first([&values, &published] {
                ScopedAllocationHold hold{0, 1}; // this thread's first allocation is the vector's first block
                published.store(&hold, std::memory_order_release);
                values.EmplaceBack(1); // parks in the first block's allocation
            });
            ScopedAllocationHold* parked = nullptr;
            while ((parked = published.load(std::memory_order_acquire)) == nullptr)
                std::this_thread::yield();
            parked->WaitUntilHeld();
            values.EmplaceBack(2);
            parked->Release();
            first.join();
        },
        "two uses of this GrowOnlyVector's writer overlapped");
}
#endif
