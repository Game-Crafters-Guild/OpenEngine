// The child of TestProcessFaultReportTests.cpp, never a test of its own: each run ends on a fault on a thread that the
// test framework does not guard, so the fault reaches the process's unhandled-exception filter. FaultReportProbeOnward
// faults on a thread that outlives its test; FaultReportProbeLocks faults while a thread holds a lock.
#include <gtest/gtest.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// The filter below installs before the fault report's: the library segment initializes before the program's own.
// The compiler warns about every use of that segment (C4073); this use is on purpose.
// The pragma moves all static initializers of this file, the test registrations too.
#pragma warning(push)
#pragma warning(disable : 4073)
#pragma init_seg(lib)
#pragma warning(pop)

namespace
{
// Bytes of each frame of the recursion, so that a thread's stack is used up after a few hundred calls.
constexpr int kStackFrameBytes = 4096;
// How long a test runs on after another thread faults: much longer than the report needs to stop the test's thread.
constexpr std::chrono::seconds kTestTimeAfterTheFault{2};
// How long the previous filter takes after a fault in a later test, as a slow symbol load does: longer than the test
// at the fault runs on.
constexpr std::chrono::seconds kSlowReportTime{5};
// How long the test after the fault runs: longer than the report, so that the process ends inside it when the report
// lets the test's thread run on.
constexpr std::chrono::seconds kLaterTestTime{60};
// The small sizes that the front end of the heap serves (its low-fragmentation heap: up to 16 KiB). Its size classes
// are 16 bytes apart up to 1 KiB; above, the step doubles with each doubling of the size (64 bytes from 1 KiB). Enough
// blocks of each size that the front end serves the size.
constexpr SIZE_T kSmallSizeStep = 16;
constexpr SIZE_T kFinestStepLimit = 1024;
constexpr SIZE_T kLargestSmallSize = 16 * 1024 - kSmallSizeStep;
constexpr int kBlocksForEachSmallSize = 64;

// Volatile, so that the compiler keeps the write and the recursion.
int* volatile s_Target = nullptr;
volatile bool s_StopRecursion = false;

// The thread that outlives its test faults when the next test sets s_FaultAllowed, and sets s_Faulting just before.
std::atomic<bool> s_FaultAllowed{false};
std::atomic<bool> s_Faulting{false};

// The tests of FaultReportProbeLocks: one thread holds a lock and parks; then another thread faults.
std::atomic<bool> s_FaultingThreadParked{false};
std::atomic<bool> s_LockHeld{false};
using LockLoaderLockFunction = LONG(NTAPI*)(ULONG, PULONG, PULONG_PTR);
// Found before the lock is taken: GetProcAddress needs the loader lock.
LockLoaderLockFunction s_LockLoaderLock = nullptr;

// The marker that the parent finds after the report: the report hands the fault to this filter. After a fault in a
// later test, the filter is slow, so that a test thread that the report does not stop starts the next test.
LONG WINAPI WriteThePreviousFilterMarker(EXCEPTION_POINTERS*)
{
    constexpr char kMarker[] = "[PROBE] The previous filter got the fault\n";
    DWORD written = 0;
    ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), kMarker, sizeof(kMarker) - 1, &written, nullptr);
    if (s_FaultAllowed.load())
        std::this_thread::sleep_for(kSlowReportTime);
    return EXCEPTION_CONTINUE_SEARCH;
}

LPTOP_LEVEL_EXCEPTION_FILTER InstallThePreviousFilter()
{
    return ::SetUnhandledExceptionFilter(WriteThePreviousFilterMarker);
}

[[maybe_unused]] const LPTOP_LEVEL_EXCEPTION_FILTER kSystemFilter = InstallThePreviousFilter();

__declspec(noinline) void WriteThroughNullPointer()
{
    *s_Target = 1;
}

__declspec(noinline) int UseUpTheStack(int depth)
{
    volatile char frame[kStackFrameBytes];
    frame[0] = static_cast<char>(depth);
    if (s_StopRecursion)
        return frame[0];
    return UseUpTheStack(depth + 1) + frame[0];
}

void UseUpTheStackFromTheTop()
{
    UseUpTheStack(0);
}

void FaultWhenAllowed()
{
    s_FaultAllowed.wait(false);
    s_Faulting.store(true);
    s_Faulting.notify_all();
    WriteThroughNullPointer();
}

// Parks until a lock is held, then faults. It starts before the lock: a thread's start needs the heap and the loader
// lock.
void FaultWhenTheLockIsHeld()
{
    s_FaultingThreadParked.store(true);
    s_FaultingThreadParked.notify_all();
    s_LockHeld.wait(false);
    WriteThroughNullPointer();
}

void HoldTheLockAndPark()
{
    s_LockHeld.store(true);
    s_LockHeld.notify_all();
    ::Sleep(INFINITE);
}

void HoldTheHeapLock()
{
    ::HeapLock(::GetProcessHeap());
    HoldTheLockAndPark();
}

// Makes the front end of the process heap serve every small size from blocks that it holds, as in a process that has
// run for a while. A small allocation then takes no heap lock, so the first step of the report that waits for the
// held lock is a large allocation inside the dump. The blocks stay allocated until the process ends.
void WarmTheSmallSizesOfTheHeap()
{
    const HANDLE heap = ::GetProcessHeap();
    for (SIZE_T size = kSmallSizeStep; size <= kLargestSmallSize;
         size += size < kFinestStepLimit ? kSmallSizeStep : std::bit_floor(size / kSmallSizeStep))
    {
        void* blocks[kBlocksForEachSmallSize];
        for (void*& block : blocks)
            block = ::HeapAlloc(heap, 0, size);
        // Half the blocks are free again, so that the front end has free blocks of each size without a new segment.
        for (int index = 0; index < kBlocksForEachSmallSize; index += 2)
            ::HeapFree(heap, 0, blocks[index]);
    }
}

void HoldTheHeapLockOfAWarmHeap()
{
    WarmTheSmallSizesOfTheHeap();
    HoldTheHeapLock();
}

void HoldTheLoaderLock()
{
    ULONG disposition = 0;
    ULONG_PTR cookie = 0;
    s_LockLoaderLock(0, &disposition, &cookie);
    HoldTheLockAndPark();
}

// Starts the faulting thread, then the thread that takes a lock with `holdTheLock`, and waits for the fault.
void FaultWhileAThreadHoldsALock(void (*holdTheLock)())
{
    std::thread faulting(FaultWhenTheLockIsHeld);
    s_FaultingThreadParked.wait(false);
    std::thread holder(holdTheLock);
    faulting.join();
    holder.join();
}

// No system dialog: the parent test reads the exit code.
void SuppressFaultDialogs()
{
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
}
} // namespace

TEST(FaultReportProbe, FaultsOnAThreadTheFrameworkDoesNotGuard)
{
    SuppressFaultDialogs();
    std::thread faulting(WriteThroughNullPointer);
    faulting.join();
}

TEST(FaultReportProbe, UsesUpTheStackOfAThreadTheFrameworkDoesNotGuard)
{
    SuppressFaultDialogs();
    std::thread faulting(UseUpTheStackFromTheTop);
    faulting.join();
}

// A thread that outlives the test that starts it, as a driver's thread does, faults while a later test runs.
TEST(FaultReportProbeOnward, StartsAThreadThatFaultsInTheNextTest)
{
    SuppressFaultDialogs();
    std::thread(FaultWhenAllowed).detach();
}

TEST(FaultReportProbeOnward, RunsWhenTheThreadFaults)
{
    s_FaultAllowed.store(true);
    s_FaultAllowed.notify_all();
    s_Faulting.wait(false);
    std::this_thread::sleep_for(kTestTimeAfterTheFault);
}

TEST(FaultReportProbeOnward, RunsOnlyWhenTheProcessOutlivesTheFault)
{
    std::this_thread::sleep_for(kLaterTestTime);
}

// A stopped thread that holds the process heap lock blocks every call that allocates on the heap.
TEST(FaultReportProbeLocks, FaultsWhileAThreadHoldsTheHeapLock)
{
    SuppressFaultDialogs();
    FaultWhileAThreadHoldsALock(HoldTheHeapLock);
}

// The same in a heap whose small sizes the front end serves: the report waits for the lock first inside the dump.
TEST(FaultReportProbeLocks, FaultsWhileAThreadHoldsTheHeapLockOfAWarmHeap)
{
    SuppressFaultDialogs();
    FaultWhileAThreadHoldsALock(HoldTheHeapLockOfAWarmHeap);
}

// A stopped thread that holds the loader lock blocks every thread that starts and every module load.
TEST(FaultReportProbeLocks, FaultsWhileAThreadHoldsTheLoaderLock)
{
    SuppressFaultDialogs();
    s_LockLoaderLock = reinterpret_cast<LockLoaderLockFunction>(
        reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "LdrLockLoaderLock")));
    ASSERT_NE(s_LockLoaderLock, nullptr);
    FaultWhileAThreadHoldsALock(HoldTheLoaderLock);
}
