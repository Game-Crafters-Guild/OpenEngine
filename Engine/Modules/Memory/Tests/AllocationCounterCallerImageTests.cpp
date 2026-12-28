// Caller-image attribution on macOS: external unhooked dylibs (GPU drivers, MoltenVK,
// system frameworks) are excluded even when their calls go through libc++, while counted
// images and callbacks inside them remain counted across threads and dynamic registration.

#include "AllocationCounterExternalProbe.h"

#include "Memory/AllocationCountScope.h"
#include "Memory/AllocationCounter.h"
#include "Memory/Testing/ScopedAllocationFault.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <thread>

namespace
{
using GameEngine::Memory::AllocationCountScope;
using GameEngine::Memory::CountWindow;
using GameEngine::Memory::Testing::FaultRepeat;
using GameEngine::Memory::Testing::ObserveAllocation;
using GameEngine::Memory::Testing::ScopedAllocationFault;

constexpr std::size_t kDirectBytes = 96;
constexpr std::size_t kHeapStringLength = 128;

void* volatile g_TestStringSink = nullptr;

void AllocateDirectInTest()
{
    void* const memory = ::operator new(kDirectBytes);
    ObserveAllocation(memory);
    ::operator delete(memory);
}

void AllocateStringInTest()
{
    std::string text(kHeapStringLength, 't');
    g_TestStringSink = text.data();
    text.append(kHeapStringLength, 'u');
    g_TestStringSink = text.data();
}

void CountedCallback()
{
    AllocateDirectInTest();
    AllocateStringInTest();
}
} // namespace

TEST(AllocationCounterCallerImageTests, AnExternalDylibsDirectAndStdLibAllocationsAreNotCounted)
{
    std::uint64_t externalThreadCount = 0;
    std::uint64_t externalProcessCount = 0;
    {
        const AllocationCountScope processScope(CountWindow::Process);
        const AllocationCountScope threadScope(CountWindow::ThisThread);
        MemoryExternalProbeAllocateDirect(kDirectBytes);
        EXPECT_EQ(MemoryExternalProbeAllocateString(kHeapStringLength), kHeapStringLength * 2);
        externalThreadCount = threadScope.Count();
        externalProcessCount = processScope.Count();
    }
    EXPECT_EQ(externalThreadCount, 0u) << "an unhooked external dylib's allocations entered a ThisThread window";
    EXPECT_EQ(externalProcessCount, 0u) << "an unhooked external dylib's allocations entered a Process window";

    std::uint64_t ownDirectCount = 0;
    std::uint64_t ownStringCount = 0;
    {
        const AllocationCountScope directScope(CountWindow::ThisThread);
        AllocateDirectInTest();
        ownDirectCount = directScope.Count();
    }
    {
        const AllocationCountScope stringScope(CountWindow::ThisThread);
        AllocateStringInTest();
        ownStringCount = stringScope.Count();
    }
    EXPECT_EQ(ownDirectCount, 1u) << "the test executable's own direct operator new was not counted";
    EXPECT_GE(ownStringCount, 2u) << "the test executable's libc++ std::string allocations were not counted";
}

TEST(AllocationCounterCallerImageTests, AnExternalDylibAllocationOnAWorkerThreadIsNotCounted)
{
    std::atomic<int> phase{0};
    std::atomic<int> donePhase{0};
    std::thread worker(
        [&]
        {
            // Warm thread-local state outside the counted windows.
            MemoryExternalProbeAllocateDirect(kDirectBytes);
            donePhase.store(1, std::memory_order_release);
            while (phase.load(std::memory_order_acquire) < 1)
                std::this_thread::yield();
            MemoryExternalProbeAllocateDirect(kDirectBytes);
            (void)MemoryExternalProbeAllocateString(kHeapStringLength);
            donePhase.store(2, std::memory_order_release);
            while (phase.load(std::memory_order_acquire) < 2)
                std::this_thread::yield();
            AllocateDirectInTest();
            AllocateStringInTest();
            donePhase.store(3, std::memory_order_release);
        });

    while (donePhase.load(std::memory_order_acquire) < 1)
        std::this_thread::yield();

    std::uint64_t externalWorkerCount = 0;
    {
        const AllocationCountScope processScope(CountWindow::Process);
        phase.store(1, std::memory_order_release);
        while (donePhase.load(std::memory_order_acquire) < 2)
            std::this_thread::yield();
        externalWorkerCount = processScope.Count();
    }

    std::uint64_t ownWorkerCount = 0;
    {
        const AllocationCountScope processScope(CountWindow::Process);
        phase.store(2, std::memory_order_release);
        while (donePhase.load(std::memory_order_acquire) < 3)
            std::this_thread::yield();
        ownWorkerCount = processScope.Count();
    }

    worker.join();
    EXPECT_EQ(externalWorkerCount, 0u) << "worker-thread allocations from an unhooked dylib were counted";
    EXPECT_GE(ownWorkerCount, 3u) << "worker-thread allocations from the test executable were missed";
}

TEST(AllocationCounterCallerImageTests, ACallbackInsideACountedImageInvokedByAnExternalDylibIsCounted)
{
    std::uint64_t callbackCount = 0;
    {
        const AllocationCountScope scope(CountWindow::ThisThread);
        MemoryExternalProbeInvokeCallback(&CountedCallback);
        callbackCount = scope.Count();
    }
    EXPECT_GE(callbackCount, 3u) << "allocations inside a counted-image callback invoked by an external dylib were missed";
}

TEST(AllocationCounterCallerImageTests, AScopedAllocationFaultDoesNotDenyAnExternalDylibAllocation)
{
    bool externalOk = false;
    std::uint32_t deniedAfterExternal = 0;
    void* deniedOwn = nullptr;
    std::uint32_t deniedAfterOwn = 0;
    {
        ScopedAllocationFault fault{kDirectBytes, 1, FaultRepeat::Every};
        externalOk = MemoryExternalProbeAllocateNothrow(kDirectBytes);
        deniedAfterExternal = fault.DeniedCount();
        deniedOwn = ::operator new(kDirectBytes, std::nothrow);
        deniedAfterOwn = fault.DeniedCount();
    }
    if (deniedOwn != nullptr)
        ::operator delete(deniedOwn);

    EXPECT_TRUE(externalOk) << "a fault denied an allocation made by an unhooked external dylib";
    EXPECT_EQ(deniedAfterExternal, 0u);
    EXPECT_EQ(deniedOwn, nullptr) << "the fault did not deny the test executable's own allocation";
    EXPECT_EQ(deniedAfterOwn, 1u);
}

TEST(AllocationCounterCallerImageTests, RegisteringAndUnregisteringAnImageTogglesCountingForItsAllocations)
{
    const void* const handle1 = GameEngine::Memory::Detail::RegisterCountedImage(MemoryExternalProbeAnchor());
    ASSERT_NE(handle1, nullptr);
    const void* const handle2 = GameEngine::Memory::Detail::RegisterCountedImage(MemoryExternalProbeAnchor());
    EXPECT_EQ(handle1, handle2);

    std::uint64_t registeredCount = 0;
    {
        const AllocationCountScope scope(CountWindow::ThisThread);
        MemoryExternalProbeAllocateDirect(kDirectBytes);
        (void)MemoryExternalProbeAllocateString(kHeapStringLength);
        registeredCount = scope.Count();
    }
    EXPECT_GE(registeredCount, 3u) << "a registered image's direct and libc++ allocations must be counted";

    // Releasing one of two registrations keeps the image registered.
    GameEngine::Memory::Detail::UnregisterCountedImage(handle2);
    std::uint64_t stillRegisteredCount = 0;
    {
        const AllocationCountScope scope(CountWindow::ThisThread);
        MemoryExternalProbeAllocateDirect(kDirectBytes);
        stillRegisteredCount = scope.Count();
    }
    EXPECT_EQ(stillRegisteredCount, 1u) << "releasing one of two registrations dropped the image early";

    GameEngine::Memory::Detail::UnregisterCountedImage(handle1);
    std::uint64_t unregisteredCount = 0;
    {
        const AllocationCountScope scope(CountWindow::ThisThread);
        MemoryExternalProbeAllocateDirect(kDirectBytes);
        (void)MemoryExternalProbeAllocateString(kHeapStringLength);
        unregisteredCount = scope.Count();
    }
    EXPECT_EQ(unregisteredCount, 0u) << "an unregistered image's allocations were still counted";
}
