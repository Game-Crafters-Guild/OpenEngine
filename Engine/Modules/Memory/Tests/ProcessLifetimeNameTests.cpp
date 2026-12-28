// Memory::ProcessLifetimeName: the copy outlives the text it was made from, and equal names give one copy, also for
// many names and many threads. The memory report has the bytes of the names.

#include "Memory/ProcessLifetimeName.h"
#include "Memory/StatsSnapshot.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

using namespace GameEngine;

namespace
{
std::uint64_t ReportedBytes()
{
    for (const Memory::StatsEntry& entry : Memory::SnapshotStats())
        if (entry.Name == "Memory.ProcessLifetimeText")
            return entry.Bytes;
    return 0;
}

// The shortest time of `kBlocks` blocks, each of which makes `kNamesInABlock` new names from `next` on. The shortest
// one has no other work of the machine in it.
std::chrono::nanoseconds ShortestBlock(std::size_t& next)
{
    constexpr std::size_t kBlocks = 10;
    constexpr std::size_t kNamesInABlock = 1'000;
    std::chrono::nanoseconds shortest = std::chrono::nanoseconds::max();
    for (std::size_t block = 0; block < kBlocks; ++block)
    {
        std::vector<std::string> names;
        for (std::size_t index = 0; index < kNamesInABlock; ++index, ++next)
            names.push_back("grown." + std::to_string(next * 7919 % 1'000'003) + ".ProcessLifetimeNameTests");
        const auto start = std::chrono::steady_clock::now();
        for (const std::string& name : names)
            Memory::ProcessLifetimeName(name);
        shortest = std::min(shortest, std::chrono::nanoseconds(std::chrono::steady_clock::now() - start));
    }
    return shortest;
}
} // namespace

TEST(ProcessLifetimeNameTests, TheCopyOutlivesItsSourceAndEqualNamesGiveOneCopy)
{
    const char* first = nullptr;
    {
        std::string owner = "Declare.WorldRender.ProcessLifetimeNameTests";
        first = Memory::ProcessLifetimeName(owner);
        owner.assign(owner.size(), 'x');
    }
    EXPECT_EQ(std::string_view(first), "Declare.WorldRender.ProcessLifetimeNameTests");
    const std::string again = "Declare.WorldRender.ProcessLifetimeNameTests";
    EXPECT_EQ(Memory::ProcessLifetimeName(again), first);
    EXPECT_NE(Memory::ProcessLifetimeName("Declare.Other.ProcessLifetimeNameTests"), first);
    EXPECT_EQ(std::string_view(Memory::ProcessLifetimeName({})), "");
}

TEST(ProcessLifetimeNameTests, TheMemoryReportHasTheBytesOfEachNameOnce)
{
    const std::string name = "Reported.ProcessLifetimeNameTests";
    const std::uint64_t before = ReportedBytes();
    Memory::ProcessLifetimeName(name);
    EXPECT_EQ(ReportedBytes(), before + name.size() + 1);
    Memory::ProcessLifetimeName(name);
    EXPECT_EQ(ReportedBytes(), before + name.size() + 1);
}

// A pool that keeps its names sorted moves half of them for each new one, so its time for a name grows with the pool.
// The two times are of one process, so a slow machine changes both.
TEST(ProcessLifetimeNameTests, ANewNameTakesNoLongerInALargePool)
{
    std::size_t next = 0;
    const std::chrono::nanoseconds small = ShortestBlock(next);
    for (; next < 200'000; ++next)
        Memory::ProcessLifetimeName("grown." + std::to_string(next * 7919 % 1'000'003) + ".ProcessLifetimeNameTests");
    const std::chrono::nanoseconds large = ShortestBlock(next);
    EXPECT_LT(large, 10 * small) << small.count() << " ns in a small pool, " << large.count() << " ns in a large one";
}

// The scale of a large open world: the threads make the same names, each in another order.
TEST(ProcessLifetimeNameTests, EightThreadsThatMakeTheSame100000NamesGetOneCopyOfEach)
{
    constexpr std::size_t kNames = 100'000;
    constexpr std::size_t kThreads = 8;
    std::vector<std::string> names;
    names.reserve(kNames);
    for (std::size_t index = 0; index < kNames; ++index)
        names.push_back("village." + std::to_string(index * 7919 % kNames) + ".ProcessLifetimeNameTests");

    std::array<std::vector<const char*>, kThreads> copies;
    {
        std::vector<std::jthread> threads;
        for (std::size_t thread = 0; thread < kThreads; ++thread)
        {
            copies[thread].resize(kNames);
            threads.emplace_back(
                [&names, &own = copies[thread], first = thread * kNames / kThreads]
                {
                    for (std::size_t step = 0; step < kNames; ++step)
                    {
                        const std::size_t index = (first + step) % kNames;
                        own[index] = Memory::ProcessLifetimeName(names[index]);
                    }
                });
        }
    }

    for (std::size_t thread = 1; thread < kThreads; ++thread)
        EXPECT_EQ(copies[thread], copies[0]) << "thread " << thread;
    for (std::size_t index = 0; index < kNames; ++index)
        ASSERT_EQ(names[index], copies[0][index]);
}

// A component that holds the text is copied as bytes.
TEST(ProcessLifetimeNameTests, TheBytesOfATextAreTheWholeText)
{
    static_assert(std::is_trivially_copyable_v<Memory::ProcessLifetimeText>);
    const std::string path(200, 'p');
    std::byte bytes[sizeof(Memory::ProcessLifetimeText)];
    {
        const Memory::ProcessLifetimeText text{path};
        std::memcpy(bytes, &text, sizeof(text));
    }
    Memory::ProcessLifetimeText copy;
    EXPECT_EQ(copy.View(), "");
    std::memcpy(&copy, bytes, sizeof(copy));
    EXPECT_EQ(copy.View(), path);
}
