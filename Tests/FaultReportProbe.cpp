// The child of TestProcessFaultReportTests.cpp: each test faults on a thread that it starts. The test framework
// guards only the thread that runs the test, so the fault reaches the process's unhandled-exception filter. Never a
// test of its own: it ends on a fault by design.
#include <gtest/gtest.h>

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

// Volatile, so that the compiler keeps the write and the recursion.
int* volatile s_Target = nullptr;
volatile bool s_StopRecursion = false;

// The marker that the parent finds after the report: the report hands the fault to this filter.
LONG WINAPI WriteThePreviousFilterMarker(EXCEPTION_POINTERS*)
{
    constexpr char kMarker[] = "[PROBE] The previous filter got the fault\n";
    DWORD written = 0;
    ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), kMarker, sizeof(kMarker) - 1, &written, nullptr);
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
