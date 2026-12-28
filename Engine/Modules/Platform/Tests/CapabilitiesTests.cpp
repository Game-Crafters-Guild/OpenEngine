#include <gtest/gtest.h>

#include "Platform/Capabilities.h"
#include "Platform/Thread.h"

using namespace GameEngine;

// A desktop host lets the application pump its own message loop, so a long
// frame never blocks the input that would end it. The editor keeps the world
// path running behind the boot project picker on exactly this answer; only a
// host that owns the frame loop (the browser's requestAnimationFrame) reports
// true and has the world parked while the picker is up.
TEST(PlatformCapabilities, DesktopHostDoesNotDriveTheFrameLoop)
{
    EXPECT_FALSE(Platform::HostDrivesFrameLoop());
}

TEST(PlatformCapabilities, DesktopThreadsCanWaitForWorkers)
{
    EXPECT_TRUE(Platform::CanBlockCurrentThread());
}

// The worker counts of common processors. Up to eight processors nothing is held back; above that, a runtime
// takes the fast cores only, and leaves processors to the threads that are not workers. No largest count holds for
// a runtime or the editor. A headless run stops at eight.
TEST(PlatformCapabilities, ARuntimeStartsOneWorkerForEachFastCore)
{
    struct Machine
    {
        const char* Name;
        std::uint32_t Processors;
        std::uint32_t FastCores;
        std::uint32_t RuntimeWorkers;
        std::uint32_t HeadlessWorkers;
    };
    constexpr Machine kMachines[] = {
        {"2 cores, 4 processors", 4, 2, 4, 4},
        {"6 cores, 6 processors", 6, 6, 6, 6},
        {"4 cores, 8 processors: a handheld PC", 8, 4, 8, 8},
        {"8 processors of a laptop with 4 fast and 4 slow cores", 8, 4, 8, 8},
        {"6 cores, 12 processors", 12, 6, 8, 8},
        {"8 cores, 16 processors", 16, 8, 8, 8},
        {"12 fast and 4 slow cores, 16 processors", 16, 12, 12, 8},
        {"16 cores, 16 processors", 16, 16, 12, 8},
        {"12 cores, 24 processors", 24, 12, 12, 8},
        {"8 fast and 8 slow cores, 24 processors", 24, 8, 8, 8},
        {"16 fast and 8 slow cores, 24 processors", 24, 16, 16, 8},
        {"8 fast and 16 slow cores, 32 processors", 32, 8, 8, 8},
        {"16 cores, 32 processors", 32, 16, 16, 8},
        {"64 cores, 128 processors", 128, 64, 64, 8},
    };
    for (const Machine& machine : kMachines)
    {
        SCOPED_TRACE(machine.Name);
        EXPECT_EQ(Platform::WorkerCountFor(Platform::WorkerPoolUse::Runtime, machine.Processors, machine.FastCores),
                  machine.RuntimeWorkers);
        EXPECT_EQ(Platform::WorkerCountFor(Platform::WorkerPoolUse::Headless, machine.Processors, machine.FastCores),
                  machine.HeadlessWorkers);
        EXPECT_EQ(Platform::WorkerCountFor(Platform::WorkerPoolUse::Editor, machine.Processors, machine.FastCores),
                  machine.Processors);
    }
}

// A desktop editor runs its channels' blocking jobs (builds, compiles) on up to
// 64 blocking threads; the threaded web build has room for one beside its
// compute workers in the pre-spawned pthread pool.
TEST(PlatformCapabilities, DesktopBlockingThreadBudgetIs64)
{
    EXPECT_EQ(Platform::BlockingThreadBudget(), 64u);
}
