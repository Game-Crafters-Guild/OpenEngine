// Compiled into every Windows test executable whose link closure holds Logger (cmake/TestProcessFaultReport.cmake).
// A fault that no handler takes stops all other threads, writes a block to stderr and one line beside the XML record,
// has the dump writer (TestProcessFaultDumpWriter_Win32.cpp) write a dump to GE_TEST_CRASH_DUMP_DIR (else beside the
// XML record, else beside the executable) and name the frames, then ends the process with the code of the fault. The
// report allocates nothing: a stopped thread can hold the heap lock.
#if defined(GE_LOGGER_LINKED)

#include "Logger/Backtrace.h"
#include "Types/PathUtils.h"

#include "TestProcessCurrentTest.h"
#include "TestProcessFaultReportTimeLimit.h"
#include "TestProcessFaultShare.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <winternl.h>

namespace GameEngine::TestUtils
{
CurrentTestRecord& CurrentTest()
{
    static constinit CurrentTestRecord s_Record;
    return s_Record;
}

std::int64_t SystemTimeNow()
{
    FILETIME now{};
    ::GetSystemTimePreciseAsFileTime(&now);
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime);
}
} // namespace GameEngine::TestUtils

namespace
{
using GameEngine::TestUtils::CurrentTestRecord;
using GameEngine::TestUtils::FaultDumpOutcome;
using GameEngine::TestUtils::FaultShare;
using GameEngine::TestUtils::StartedTest;
using GameEngine::TestUtils::kFaultPathCapacity;

// How long the program start waits for the dump writer to start.
constexpr DWORD kWriterStartTimeLimitMilliseconds = 30000;
// How long a second faulting thread waits for the first thread's report before it ends the process.
constexpr std::chrono::seconds kSecondFaultWait{60};
// How long the report can take, the dump and the symbol names of the dump writer included, before its watchdog ends the
// process: a stopped thread can hold a lock that a step of the report needs. Longer than the dump and the symbol load
// of a large test executable.
constexpr std::chrono::milliseconds kReportTimeLimit = std::chrono::seconds{180};
// Test-only, in milliseconds: the tests of the report shorten its time limit (FaultReportTimeLimitFor), and delay the
// stop of the other threads.
constexpr const wchar_t* kTimeLimitVariable = L"GE_TEST_FAULT_REPORT_TIME_LIMIT_MS";
constexpr const wchar_t* kStopDelayVariable = L"GE_TEST_FAULT_REPORT_STOP_DELAY_MS";
// The threads that the report stops: more than a test process has.
constexpr int kMaxStoppedThreads = 4096;
// Passes over the threads of the process: each pass also stops the threads that started during the pass before.
constexpr int kMaxStopPasses = 8;
// ThreadQuerySetWin32StartAddress: not in the enumeration of winternl.h.
constexpr THREADINFOCLASS kThreadStartAddress = static_cast<THREADINFOCLASS>(9);
using QueryThreadFunction = NTSTATUS(NTAPI*)(HANDLE, THREADINFOCLASS, PVOID, ULONG, PULONG);
using CreateFileFunction = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER,
                                            ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
// The system time counts in 100 ns units.
constexpr double kSystemTimeUnitsPerSecond = 1.0e7;
constexpr DWORD kHeapCorruptionCode = 0xC0000374;
constexpr DWORD kCppExceptionCode = 0xE06D7363;
constexpr const wchar_t* kDumpFolderVariable = L"GE_TEST_CRASH_DUMP_DIR";
constexpr const wchar_t* kXmlOutputFlag = L"--gtest_output=xml:";
constexpr const wchar_t* kDeathTestChildFlag = L"--gtest_internal_run_death_test";

// The dump's place, built once at start so that the filter allocates no path. Never destroyed: a fault
// during static destruction still finds it, and the dump writer reads File from this process.
struct DumpPlace
{
    std::filesystem::path File;
    std::string FileUtf8;
};
DumpPlace* s_DumpPlace = nullptr;

LPTOP_LEVEL_EXCEPTION_FILTER s_PreviousFilter = nullptr;

// Found when the report installs: a lookup at the fault can need the loader lock, which a stopped thread can hold.
QueryThreadFunction s_QueryThread = nullptr;
CreateFileFunction s_CreateFile = nullptr;

// The watchdog: parked on s_WatchdogStart from program start, so that at the fault it needs no loader lock and no heap.
HANDLE s_WatchdogStart = nullptr;
DWORD s_WatchdogThread = 0;
DWORD s_TimeLimitMilliseconds = static_cast<DWORD>(kReportTimeLimit.count());
DWORD s_StopDelayMilliseconds = 0;

// The dump writer, started at program start, and the memory that it reads and writes. An in-process dump stops every
// other thread, the watchdog too, and then can wait for the heap lock that a stopped thread holds.
constinit FaultShare s_Share;
HANDLE s_FaultEvent = nullptr;
HANDLE s_DumpDoneEvent = nullptr;
HANDLE s_NamesDoneEvent = nullptr;
HANDLE s_WriterProcess = nullptr;
// Why no writer runs: the system error of a failed step, else the exit code of the start step.
DWORD s_WriterStartSystemError = ERROR_SUCCESS;
DWORD s_WriterStartExitCode = 0;
// The line that a fault writes when no writer runs, built at program start: the fault formats no text for it.
char s_WriterNotStartedLine[512];
DWORD s_WriterNotStartedLength = 0;

// The thread that writes the report, 0 before the first fault. Only that thread uses the buffers below,
// which are static so that a stack that is used up still has room for the report.
std::atomic<DWORD> s_ReportingThread{0};
std::atomic<DWORD> s_FirstCode{0};
char s_Line[1024];
char s_Marker[2048];
CONTEXT s_Walk;
CONTEXT s_StoppedContext;
wchar_t s_ModulePath[MAX_PATH];
char s_ModuleName[MAX_PATH];
DWORD s_StoppedThreads[kMaxStoppedThreads];
int s_StoppedCount = 0;
int s_NotStoppedCount = 0;
// The fault's time and the test record's counts at the fault, read before the other threads stop.
std::int64_t s_FaultTime = 0;
// The processor cycles of the faulting thread at the fault, 0 when the system does not say.
std::uint64_t s_CyclesAtFault = 0;
std::uint32_t s_StartedAtFault = 0;
std::uint32_t s_EndedAtFault = 0;
std::uint32_t s_FailedAtFault = 0;
// Where a time falls among the tests: "during <test>" and the like.
char s_Place[320];

// Writes `format` and a line end to stderr through `buffer`, without the CRT stream and its lock.
void WriteLine(char* buffer, size_t size, _Printf_format_string_ const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = std::vsnprintf(buffer, size - 1, format, arguments);
    va_end(arguments);
    if (length < 0)
        return;
    if (static_cast<size_t>(length) > size - 2)
        length = static_cast<int>(size - 2);
    buffer[length] = '\n';
    DWORD written = 0;
    ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), buffer, static_cast<DWORD>(length + 1), &written, nullptr);
}

// Appends `format` to s_Marker after its first `length` characters and returns the new length. The text is cut when
// the buffer is full; one character stays free for the line end.
size_t AppendToMarker(size_t length, _Printf_format_string_ const char* format, ...)
{
    const size_t room = sizeof(s_Marker) - 1 - length;
    if (room <= 1)
        return length;
    va_list arguments;
    va_start(arguments, format);
    const int added = std::vsnprintf(s_Marker + length, room, format, arguments);
    va_end(arguments);
    if (added < 0)
        return length;
    return length + (static_cast<size_t>(added) < room ? static_cast<size_t>(added) : room - 1);
}

const char* FaultKind(DWORD code)
{
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
    case EXCEPTION_BREAKPOINT: return "breakpoint";
    case kHeapCorruptionCode: return "heap corruption";
    case kCppExceptionCode: return "C++ exception";
    default: return "exception";
    }
}

const char* AccessKind(ULONG_PTR access)
{
    if (access == EXCEPTION_WRITE_FAULT)
        return "write";
    if (access == EXCEPTION_EXECUTE_FAULT)
        return "execute";
    return "read";
}

void WriteHeader(const EXCEPTION_RECORD& record)
{
    const DWORD code = record.ExceptionCode;
    const bool hasAccess = (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
                           record.NumberParameters >= 2;
    if (hasAccess)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Unhandled %s (0x%08lX): %s of address 0x%llX, on thread %lu",
                  FaultKind(code), code, AccessKind(record.ExceptionInformation[0]),
                  static_cast<unsigned long long>(record.ExceptionInformation[1]), ::GetCurrentThreadId());
        return;
    }
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] Unhandled %s (0x%08lX), on thread %lu", FaultKind(code), code,
              ::GetCurrentThreadId());
}

// The file name of the module that holds `address`, as UTF-8 in s_ModuleName, and the module's base; false when no
// loaded module holds it.
bool FindModule(DWORD64 address, DWORD64& base)
{
    HMODULE module = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(address), &module))
        return false;
    const DWORD length = ::GetModuleFileNameW(module, s_ModulePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
        return false;
    const wchar_t* separator = std::wcsrchr(s_ModulePath, L'\\');
    const wchar_t* name = separator ? separator + 1 : s_ModulePath;
    if (::WideCharToMultiByte(CP_UTF8, 0, name, -1, s_ModuleName, sizeof(s_ModuleName), nullptr, nullptr) == 0)
        return false;
    base = reinterpret_cast<DWORD64>(module);
    return true;
}

bool FindModuleGuarded(DWORD64 address, DWORD64& base)
{
    __try
    {
        return FindModule(address, base);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// One line per frame: the module and the offset in it. No DbgHelp, so it needs no lock and little stack.
void WriteFrames()
{
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] Frames:");
    for (int index = 0; index < s_Share.FrameCount; ++index)
    {
        const DWORD64 address = s_Share.Frames[index];
        DWORD64 base = 0;
        if (FindModuleGuarded(address, base))
            WriteLine(s_Line, sizeof(s_Line), "[CRASH]   #%d %s+0x%llX", index, s_ModuleName,
                      static_cast<unsigned long long>(address - base));
        else
            WriteLine(s_Line, sizeof(s_Line), "[CRASH]   #%d 0x%llX (no module)", index,
                      static_cast<unsigned long long>(address));
    }
}

// Waits until the dump writer sets `event`; false when the writer ended first. The watchdogs bound the wait.
bool WaitForTheWriter(HANDLE event)
{
    const HANDLE waits[] = {event, s_WriterProcess};
    return ::WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0;
}

void WriteDumpOutcome()
{
    if (s_DumpPlace == nullptr)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump not written: no folder for it (set %ls)", kDumpFolderVariable);
        return;
    }
    if (s_Share.DumpOutcome != FaultDumpOutcome::Written)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump not written: %s (error %lu); the dump writer left no file",
                  s_DumpPlace->FileUtf8.c_str(), static_cast<unsigned long>(s_Share.DumpError));
        return;
    }
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump written: %s", s_DumpPlace->FileUtf8.c_str());
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump size: %llu bytes",
              static_cast<unsigned long long>(s_Share.DumpBytes));
}

// The frames again with the symbol names that the dump writer found, after the dump: a symbol file can be large, and
// its load must not delay the dump.
void WriteNamedFrames()
{
    if (!s_Share.NamesFound)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Frames with symbol names: none, the dump writer read no symbols");
        return;
    }
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] Frames with symbol names:");
    for (int index = 0; index < s_Share.FrameCount; ++index)
    {
        const char* name = s_Share.Names[index];
        WriteLine(s_Line, sizeof(s_Line), "[CRASH]   #%d %s+0x%llX", index, name[0] != '\0' ? name : "?",
                  static_cast<unsigned long long>(s_Share.Displacements[index]));
    }
}

// Hands the fault to the dump writer, which writes the dump and names the frames from outside this process, and writes
// what it did.
void WriteDumpAndNamedFrames(EXCEPTION_POINTERS* exception)
{
    if (s_WriterProcess == nullptr)
    {
        DWORD written = 0;
        ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), s_WriterNotStartedLine, s_WriterNotStartedLength, &written,
                    nullptr);
        return;
    }
    s_Share.FaultCode = exception->ExceptionRecord->ExceptionCode;
    s_Share.FaultingThread = ::GetCurrentThreadId();
    s_Share.ExceptionPointers = reinterpret_cast<std::uintptr_t>(exception);
    s_Share.FaultTime = s_FaultTime;
    s_Share.StandardError = reinterpret_cast<std::uintptr_t>(::GetStdHandle(STD_ERROR_HANDLE));
    ::SetEvent(s_FaultEvent);
    if (!WaitForTheWriter(s_DumpDoneEvent))
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump not written: the dump writer ended before the dump");
        return;
    }
    WriteDumpOutcome();
    if (!WaitForTheWriter(s_NamesDoneEvent))
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Frames with symbol names: none, the dump writer ended");
        return;
    }
    WriteNamedFrames();
}

bool IsStopped(DWORD thread)
{
    for (int index = 0; index < s_StoppedCount; ++index)
    {
        if (s_StoppedThreads[index] == thread)
            return true;
    }
    return false;
}

// Suspends `thread` and waits until it stops: SuspendThread returns before the thread stops, and the read of its
// registers waits for the stop.
bool StopThread(DWORD thread)
{
    const HANDLE handle = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, thread);
    if (handle == nullptr)
        return false;
    const bool suspended = ::SuspendThread(handle) != static_cast<DWORD>(-1);
    if (suspended)
    {
        s_StoppedContext.ContextFlags = CONTEXT_CONTROL;
        ::GetThreadContext(handle, &s_StoppedContext);
    }
    ::CloseHandle(handle);
    return suspended;
}

// Stops every thread of the process except this one and `exempt`, until a pass finds no thread that it did not try.
// The threads stay stopped: the process ends after the report.
void StopOtherThreads(DWORD exempt)
{
    const DWORD process = ::GetCurrentProcessId();
    const DWORD self = ::GetCurrentThreadId();
    for (int pass = 0; pass < kMaxStopPasses; ++pass)
    {
        const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
            return;
        bool foundNew = false;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = ::Thread32First(snapshot, &entry); more; more = ::Thread32Next(snapshot, &entry))
        {
            const DWORD thread = entry.th32ThreadID;
            if (entry.th32OwnerProcessID != process || thread == self || thread == exempt || IsStopped(thread))
                continue;
            if (s_StoppedCount == kMaxStoppedThreads)
                break;
            foundNew = true;
            s_StoppedThreads[s_StoppedCount++] = thread;
            if (!StopThread(thread))
                ++s_NotStoppedCount;
        }
        ::CloseHandle(snapshot);
        if (!foundNew)
            return;
    }
}

// Waits for the fault, then ends the process when the report does not end within the time limit. Only system calls run
// here: a stopped thread can hold the heap lock or the loader lock.
DWORD WINAPI EndTheProcessAfterTheTimeLimit(void*)
{
    ::WaitForSingleObject(s_WatchdogStart, INFINITE);
    ::Sleep(s_TimeLimitMilliseconds);
    constexpr char kLine[] =
        "[CRASH] The report did not end in its time limit: a stopped thread can hold a lock that it needs. The "
        "process ends.\n";
    DWORD written = 0;
    ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), kLine, sizeof(kLine) - 1, &written, nullptr);
    ::TerminateProcess(::GetCurrentProcess(), s_FirstCode.load());
    return 0;
}

// Starts the watchdog at program start, parked on its event: a thread that starts at the fault needs the loader lock
// and the heap. No watchdog when the system makes no event or no thread.
void ParkWatchdog()
{
    s_WatchdogStart = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (s_WatchdogStart == nullptr)
        return;
    const HANDLE thread = ::CreateThread(nullptr, 0, EndTheProcessAfterTheTimeLimit, nullptr, 0, &s_WatchdogThread);
    if (thread == nullptr)
    {
        s_WatchdogThread = 0;
        return;
    }
    ::CloseHandle(thread);
}

// The whole number of milliseconds in `value`; false when `value` is null, empty or not a whole number.
bool ParseMilliseconds(const wchar_t* value, unsigned long& milliseconds)
{
    if (value == nullptr || value[0] == L'\0')
        return false;
    wchar_t* end = nullptr;
    milliseconds = std::wcstoul(value, &end, 10);
    return end != nullptr && *end == L'\0';
}

// "module+0xOFFSET" or "0xADDRESS (no module)" for `address`, appended to the marker.
size_t AppendLocationToMarker(size_t length, DWORD64 address)
{
    DWORD64 base = 0;
    if (FindModuleGuarded(address, base))
        return AppendToMarker(length, "%s+0x%llX", s_ModuleName, static_cast<unsigned long long>(address - base));
    return AppendToMarker(length, "0x%llX (no module)", static_cast<unsigned long long>(address));
}

// The address where the system started the calling thread, or 0 when the system does not say.
DWORD64 StartAddressOfThisThread()
{
    void* start = nullptr;
    if (s_QueryThread == nullptr ||
        s_QueryThread(::GetCurrentThread(), kThreadStartAddress, &start, sizeof(start), nullptr) < 0)
        return 0;
    return reinterpret_cast<DWORD64>(start);
}

// The entry of the last test on record that started at or before `time`, among the first `started` tests; null when
// none did.
const StartedTest* TestStartedBy(const CurrentTestRecord& record, std::uint32_t started, std::int64_t time)
{
    constexpr std::uint32_t kEntryCount = CurrentTestRecord::kEntryCount;
    const std::uint32_t whole = started < kEntryCount ? started : kEntryCount - 1;
    for (std::uint32_t back = 1; back <= whole; ++back)
    {
        const StartedTest& entry = record.Entries[(started - back) % kEntryCount];
        if (entry.StartTime <= time)
            return &entry;
    }
    return nullptr;
}

// Writes into `text` where `time` falls among the first `started` tests: "during <test>", "after <test> ended",
// "before the first test" or "before the oldest test on record".
void DescribeTestAt(const CurrentTestRecord& record, std::uint32_t started, std::int64_t time, char* text,
                    size_t size)
{
    const StartedTest* test = TestStartedBy(record, started, time);
    if (test == nullptr)
    {
        std::snprintf(text, size, "%s",
                      started < CurrentTestRecord::kEntryCount ? "before the first test"
                                                               : "before the oldest test on record");
        return;
    }
    const std::int64_t end = test->EndTime.load();
    if (end != 0 && end < time)
        std::snprintf(text, size, "after %s ended", test->FullName);
    else
        std::snprintf(text, size, "during %s", test->FullName);
}

double SecondsBetween(std::int64_t earlier, std::int64_t later)
{
    return static_cast<double>(later - earlier) / kSystemTimeUnitsPerSecond;
}

// The test at the fault, to stderr and to the start of the marker. The record is read by the time of the fault, so a
// test that started after the fault and before the other threads stopped is not the test at the fault.
size_t WriteTestAtTheFault(const CurrentTestRecord& record, size_t length)
{
    if (!record.HasListener.load())
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] The test at the fault: unknown, the program has no test listener");
        return AppendToMarker(length, "test unknown");
    }
    const StartedTest* test = TestStartedBy(record, s_StartedAtFault, s_FaultTime);
    const std::int64_t end = test != nullptr ? test->EndTime.load() : 0;
    if (test != nullptr && (end == 0 || end >= s_FaultTime))
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] The test at the fault: %s, %.3f s after it started",
                  test->FullName, SecondsBetween(test->StartTime, s_FaultTime));
        length = AppendToMarker(length, "test %s", test->FullName);
    }
    else
    {
        DescribeTestAt(record, s_StartedAtFault, s_FaultTime, s_Place, sizeof(s_Place));
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] The test at the fault: none, %s", s_Place);
        length = AppendToMarker(length, "test none, %s", s_Place);
    }
    const std::uint32_t startedNow = record.Started.load();
    if (startedNow > s_StartedAtFault)
        WriteLine(s_Line, sizeof(s_Line),
                  "[CRASH] Tests that started after the fault, before the report stopped the threads: %u, the last %s",
                  startedNow - s_StartedAtFault,
                  record.Entries[(startedNow - 1) % CurrentTestRecord::kEntryCount].FullName);
    return length;
}

// When the system made the calling thread, in the units of StartedTest::StartTime; 0 when the system does not say.
std::int64_t BirthOfThisThread()
{
    FILETIME creation{};
    FILETIME exitTime{};
    FILETIME kernelTime{};
    FILETIME userTime{};
    if (!::GetThreadTimes(::GetCurrentThread(), &creation, &exitTime, &kernelTime, &userTime))
        return 0;
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(creation.dwHighDateTime) << 32) |
                                     creation.dwLowDateTime);
}

// The faulting thread against the test's thread, to stderr and to the marker. A thread that is not the test's thread
// also gets its start address and the test that ran when the system made it: a driver's thread can fault tests after
// the test that made it.
size_t WriteFaultingThread(const CurrentTestRecord& record, size_t length, const EXCEPTION_RECORD& fault)
{
    const DWORD thread = ::GetCurrentThreadId();
    const StartedTest* test = TestStartedBy(record, s_StartedAtFault, s_FaultTime);
    const DWORD testThread = test != nullptr ? test->Thread : 0;
    length = AppendToMarker(length, "; %s (0x%08lX) on thread %lu", FaultKind(fault.ExceptionCode),
                            fault.ExceptionCode, thread);
    if (thread == testThread)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] The fault is on the test's thread %lu", thread);
        length = AppendToMarker(length, ", the test's thread");
    }
    else
    {
        char relation[64];
        if (testThread != 0)
            std::snprintf(relation, sizeof(relation), "not the test's thread %lu", testThread);
        else
            std::snprintf(relation, sizeof(relation), "not a test's thread");
        const std::int64_t birth = BirthOfThisThread();
        if (birth != 0)
            DescribeTestAt(record, s_StartedAtFault, birth, s_Place, sizeof(s_Place));
        else
            std::snprintf(s_Place, sizeof(s_Place), "at a time the system does not give");
        const DWORD64 start = StartAddressOfThisThread();
        DWORD64 base = 0;
        if (start != 0 && FindModuleGuarded(start, base))
            WriteLine(s_Line, sizeof(s_Line), "[CRASH] The fault is on thread %lu, %s; it started at %s+0x%llX, %s",
                      thread, relation, s_ModuleName, static_cast<unsigned long long>(start - base), s_Place);
        else
            WriteLine(s_Line, sizeof(s_Line), "[CRASH] The fault is on thread %lu, %s; it started at 0x%llX, %s",
                      thread, relation, static_cast<unsigned long long>(start), s_Place);
        if (birth != 0)
            WriteLine(s_Line, sizeof(s_Line), "[CRASH] The thread started %.3f s before the fault",
                      SecondsBetween(birth, s_FaultTime));
        // Few cycles mean that the thread faulted soon after its first run, as a driver's thread does that first runs
        // after its device was destroyed. A new thread with an empty start routine uses 0.5 to 1.2 million cycles.
        if (s_CyclesAtFault != 0)
            WriteLine(s_Line, sizeof(s_Line), "[CRASH] The thread used %llu processor cycles before the fault",
                      static_cast<unsigned long long>(s_CyclesAtFault));
        length = AppendToMarker(length, ", %s, started at ", relation);
        length = AppendLocationToMarker(length, start);
        length = AppendToMarker(length, " %s", s_Place);
    }
    length = AppendToMarker(length, "; at ");
    return AppendLocationToMarker(length, reinterpret_cast<DWORD64>(fault.ExceptionAddress));
}

// The count of tests that ended before the fault, to stderr and to the marker.
size_t WriteEndedTests(size_t length)
{
    const std::uint32_t ended = s_EndedAtFault;
    const std::uint32_t failed = s_FailedAtFault;
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] Tests that ended before the fault: %u, of which %u failed", ended,
              failed);
    return AppendToMarker(length, "; %u %s ended before it, %u failed", ended, ended == 1 ? "test" : "tests", failed);
}

// Opens the marker file at the NT path `path` for writing. NtCreateFile takes the path as it is, and CreateFileW
// converts it on the process heap, whose lock a stopped thread can hold.
NTSTATUS OpenMarkerFile(const wchar_t* path, HANDLE& file)
{
    const size_t bytes = std::wcslen(path) * sizeof(wchar_t);
    if (bytes > (std::numeric_limits<USHORT>::max)())
        return static_cast<NTSTATUS>(STATUS_INVALID_PARAMETER);
    UNICODE_STRING name{};
    name.Buffer = const_cast<wchar_t*>(path);
    name.Length = static_cast<USHORT>(bytes);
    name.MaximumLength = static_cast<USHORT>(bytes);
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
    IO_STATUS_BLOCK status{};
    return s_CreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &attributes, &status, nullptr, FILE_ATTRIBUTE_NORMAL,
                        FILE_SHARE_READ, FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                        nullptr, 0);
}

// Writes the marker, one line, to the file beside the run's XML record, before any step of the report that can wait
// for a lock. Nothing when the run names no XML file.
void WriteMarkerFile(const CurrentTestRecord& record, size_t length)
{
    const wchar_t* path = record.MarkerPath.load();
    if (path == nullptr)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Marker file not written: the run names no XML file");
        return;
    }
    if (s_CreateFile == nullptr)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Marker file not written: ntdll has no NtCreateFile");
        return;
    }
    s_Marker[length++] = '\n';
    HANDLE file = nullptr;
    const NTSTATUS opened = OpenMarkerFile(path, file);
    // An NTSTATUS below 0 is an error.
    if (opened < 0)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Marker file not written beside the XML record (status 0x%08lX)",
                  static_cast<unsigned long>(opened));
        return;
    }
    DWORD written = 0;
    const bool done = ::WriteFile(file, s_Marker, static_cast<DWORD>(length), &written, nullptr) && written == length;
    const DWORD error = done ? ERROR_SUCCESS : ::GetLastError();
    ::CloseHandle(file);
    if (done)
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Marker file written beside the XML record");
    else
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Marker file not written beside the XML record (error %lu)",
                  static_cast<unsigned long>(error));
}

// The place of the dump for the marker: the dump is written after the marker.
size_t AppendDumpToMarker(size_t length, DWORD code)
{
    if (code == EXCEPTION_STACK_OVERFLOW)
        return AppendToMarker(length, "; dump none, the stack of the thread is used up");
    if (s_DumpPlace == nullptr)
        return AppendToMarker(length, "; dump none, no folder for it");
    return AppendToMarker(length, "; dump %s", s_DumpPlace->FileUtf8.c_str());
}

LONG WINAPI ReportUnhandledFault(EXCEPTION_POINTERS* exception)
{
    if (exception == nullptr || exception->ExceptionRecord == nullptr || exception->ContextRecord == nullptr)
        return s_PreviousFilter ? s_PreviousFilter(exception) : EXCEPTION_CONTINUE_SEARCH;

    const DWORD thread = ::GetCurrentThreadId();
    const DWORD code = exception->ExceptionRecord->ExceptionCode;
    DWORD reporter = 0;
    if (!s_ReportingThread.compare_exchange_strong(reporter, thread))
    {
        char line[160];
        if (reporter == thread)
        {
            WriteLine(line, sizeof(line), "[CRASH] A fault (0x%08lX) inside the fault report ends the process", code);
            ::TerminateProcess(::GetCurrentProcess(), s_FirstCode.load());
        }
        WriteLine(line, sizeof(line), "[CRASH] Thread %lu also faulted (0x%08lX) while thread %lu writes the report",
                  thread, code, reporter);
        ::Sleep(static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(kSecondFaultWait).count()));
        ::TerminateProcess(::GetCurrentProcess(), s_FirstCode.load());
        return EXCEPTION_CONTINUE_SEARCH;
    }

    s_FirstCode.store(code);
    // Read the time and the count of started tests first: a test that starts later is not the test at the fault. A
    // starved thread stops the others late, so the report runs at the highest priority.
    s_FaultTime = GameEngine::TestUtils::SystemTimeNow();
    ULONG64 cycles = 0;
    s_CyclesAtFault = ::QueryThreadCycleTime(::GetCurrentThread(), &cycles) ? cycles : 0;
    const CurrentTestRecord& record = GameEngine::TestUtils::CurrentTest();
    s_StartedAtFault = record.Started.load();
    s_EndedAtFault = record.Ended.load();
    s_FailedAtFault = record.Failed.load();
    // The time limit counts from the fault.
    if (s_WatchdogStart != nullptr)
        ::SetEvent(s_WatchdogStart);
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (s_StopDelayMilliseconds != 0)
        ::Sleep(s_StopDelayMilliseconds);
    // Then stop the other threads: no later test starts, and the dump holds the state at the fault.
    StopOtherThreads(s_WatchdogThread);

    WriteHeader(*exception->ExceptionRecord);
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] Threads stopped at the fault: %d, not stopped: %d",
              s_StoppedCount - s_NotStoppedCount, s_NotStoppedCount);
    size_t marker = WriteTestAtTheFault(record, 0);
    marker = WriteFaultingThread(record, marker, *exception->ExceptionRecord);
    marker = WriteEndedTests(marker);
    marker = AppendDumpToMarker(marker, code);
    // The line goes to disk before the frames, the dump and the symbol names, which can wait for a held lock.
    WriteMarkerFile(record, marker);
    s_Walk = *exception->ContextRecord;
    s_Share.FrameCount = Logger::CaptureBacktraceFromContext(s_Walk, s_Share.Frames);
    WriteFrames();
    // The used-up stack keeps the report short: no hand-over to the dump writer.
    if (code == EXCEPTION_STACK_OVERFLOW)
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump not written: the stack of the thread is used up");
    else
        WriteDumpAndNamedFrames(exception);
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] End of the fault report");
    if (s_PreviousFilter != nullptr)
        s_PreviousFilter(exception);
    // The other threads stay stopped, so the process ends here with the code of the fault.
    ::TerminateProcess(::GetCurrentProcess(), code);
    return EXCEPTION_CONTINUE_SEARCH;
}

// The absolute folder of the run's XML record (--gtest_output=xml:<path>), or empty. Read from the command line at
// start, against the folder that the run starts in: the test framework parses its flags after this file's start.
std::filesystem::path XmlRecordFolder(std::error_code& error)
{
    const std::wstring_view commandLine = ::GetCommandLineW();
    const std::size_t flag = commandLine.find(kXmlOutputFlag);
    if (flag == std::wstring_view::npos)
        return {};
    const std::size_t begin = flag + std::wcslen(kXmlOutputFlag);
    const bool quoted = flag > 0 && commandLine[flag - 1] == L'"';
    const std::size_t end = commandLine.find(quoted ? L'"' : L' ', begin);
    const std::filesystem::path value(commandLine.substr(begin, end == std::wstring_view::npos ? end : end - begin));
    if (value.empty())
        return {};
    const std::filesystem::path record = std::filesystem::absolute(value, error);
    // A value that ends in a separator names a folder for the record.
    return record.has_filename() ? record.parent_path() : record;
}

// The system's path of this executable, or empty: Platform, which names it too, is not in every test process.
std::filesystem::path ExecutablePath()
{
    std::wstring executablePath(kFaultPathCapacity, L'\0');
    const DWORD length = ::GetModuleFileNameW(nullptr, executablePath.data(), kFaultPathCapacity);
    if (length == 0 || length >= kFaultPathCapacity)
        return {};
    executablePath.resize(length);
    return std::filesystem::path(std::move(executablePath));
}

DumpPlace* BuildDumpPlace(const std::filesystem::path& executable)
{
    if (executable.empty())
        return nullptr;
    std::error_code error;
    const wchar_t* folderValue = ::_wgetenv(kDumpFolderVariable);
    std::filesystem::path folder = folderValue != nullptr && folderValue[0] != L'\0'
                                       ? std::filesystem::path(folderValue)
                                       : XmlRecordFolder(error);
    // Never the temp folder: for a run that is started by hand, that is the user's own.
    if (folder.empty() || error)
        folder = executable.parent_path();

    auto* place = new DumpPlace();
    place->File = folder / (executable.stem().native() + L"-" + std::to_wstring(::GetCurrentProcessId()) + L".dmp");
    place->FileUtf8 = GameEngine::PathToUtf8(place->File);
    return place;
}

// Runs the start step of the dump writer beside `executable` and waits for its end: the step starts the writer, which
// is then no child of this process, and puts the writer's handle in s_Share. False when no writer runs, with
// s_WriterStartSystemError or s_WriterStartExitCode set.
bool RunTheWriterStartStep(const std::filesystem::path& executable)
{
    const std::filesystem::path writer = executable.parent_path() / GameEngine::TestUtils::kFaultDumpWriterFile;
    std::wstring commandLine = L"\"" + writer.native() + L"\" detach " + std::to_wstring(::GetCurrentProcessId()) +
                               L" " + std::to_wstring(reinterpret_cast<std::uintptr_t>(&s_Share));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION step{};
    if (!::CreateProcessW(writer.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                          nullptr, &startup, &step))
    {
        s_WriterStartSystemError = ::GetLastError();
        return false;
    }
    ::CloseHandle(step.hThread);
    DWORD exitCode = WAIT_TIMEOUT;
    if (::WaitForSingleObject(step.hProcess, kWriterStartTimeLimitMilliseconds) == WAIT_OBJECT_0)
        ::GetExitCodeProcess(step.hProcess, &exitCode);
    else
        ::TerminateProcess(step.hProcess, WAIT_TIMEOUT);
    ::CloseHandle(step.hProcess);
    s_WriterStartExitCode = exitCode;
    return exitCode == 0 && s_Share.WriterProcess != 0;
}

// Formats `format` into s_WriterNotStartedLine; a text that does not fit is cut.
void SetWriterNotStartedLine(_Printf_format_string_ const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    const int length = std::vsnprintf(s_WriterNotStartedLine, sizeof(s_WriterNotStartedLine), format, arguments);
    va_end(arguments);
    // vsnprintf gives the length of the whole text, also when it cuts the text.
    const DWORD capacity = sizeof(s_WriterNotStartedLine) - 1;
    s_WriterNotStartedLength = length < 0 ? 0 : (std::min)(static_cast<DWORD>(length), capacity);
}

// Builds the line that a fault writes when no writer runs: why, and what to do where a person can act.
void BuildWriterNotStartedLine()
{
    const wchar_t* writer = GameEngine::TestUtils::kFaultDumpWriterFile;
    const DWORD exitCode = s_WriterStartExitCode;
    if (s_WriterStartSystemError == ERROR_FILE_NOT_FOUND)
        SetWriterNotStartedLine("[CRASH] Dump not written: the dump writer %ls is not beside the test program: build "
                                "the suite's target again\n",
                                writer);
    else if (s_WriterStartSystemError != ERROR_SUCCESS)
        SetWriterNotStartedLine("[CRASH] Dump not written: the dump writer %ls did not start (system error %lu)\n",
                                writer, static_cast<unsigned long>(s_WriterStartSystemError));
    // A command line or a share that the start step does not take comes from another build.
    else if (exitCode == GameEngine::TestUtils::kFaultDumpWriterExitOtherBuild ||
             exitCode == GameEngine::TestUtils::kFaultDumpWriterExitUsage)
        SetWriterNotStartedLine("[CRASH] Dump not written: the test program and the dump writer %ls are of different "
                                "builds: rebuild both (start step exit code %lu)\n",
                                writer, static_cast<unsigned long>(exitCode));
    else
        SetWriterNotStartedLine("[CRASH] Dump not written: the dump writer %ls did not start (start step exit code "
                                "%lu)\n",
                                writer, static_cast<unsigned long>(exitCode));
}

// Starts the dump writer for this process. Without the writer, a fault writes no dump and no symbol names.
void StartTheDumpWriter(const std::filesystem::path& executable)
{
    if (executable.empty())
    {
        s_WriterStartSystemError = ERROR_BAD_PATHNAME;
        return;
    }
    s_FaultEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s_DumpDoneEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s_NamesDoneEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (s_FaultEvent == nullptr || s_DumpDoneEvent == nullptr || s_NamesDoneEvent == nullptr)
    {
        s_WriterStartSystemError = ::GetLastError();
        return;
    }
    s_Share.FaultEvent = reinterpret_cast<std::uintptr_t>(s_FaultEvent);
    s_Share.DumpDoneEvent = reinterpret_cast<std::uintptr_t>(s_DumpDoneEvent);
    s_Share.NamesDoneEvent = reinterpret_cast<std::uintptr_t>(s_NamesDoneEvent);
    if (s_DumpPlace != nullptr)
    {
        s_Share.DumpPath = reinterpret_cast<std::uintptr_t>(s_DumpPlace->File.c_str());
        s_Share.DumpPathLength = static_cast<std::uint32_t>(s_DumpPlace->File.native().size());
    }
    s_Share.TimeLimitMilliseconds = s_TimeLimitMilliseconds;
    if (RunTheWriterStartStep(executable))
        s_WriterProcess = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(s_Share.WriterProcess));
}

// A death-test child is meant to die: it writes no report and no dump.
bool InstallFaultReport()
{
    if (std::wcsstr(::GetCommandLineW(), kDeathTestChildFlag) != nullptr)
        return false;
    const std::filesystem::path executable = ExecutablePath();
    s_DumpPlace = BuildDumpPlace(executable);
    if (const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll"))
    {
        s_QueryThread = reinterpret_cast<QueryThreadFunction>(
            reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtQueryInformationThread")));
        s_CreateFile =
            reinterpret_cast<CreateFileFunction>(reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtCreateFile")));
    }
    s_TimeLimitMilliseconds = static_cast<DWORD>(
        GameEngine::TestUtils::FaultReportTimeLimitFor(::_wgetenv(kTimeLimitVariable)).count());
    unsigned long stopDelay = 0;
    s_StopDelayMilliseconds = ParseMilliseconds(::_wgetenv(kStopDelayVariable), stopDelay) ? stopDelay : 0;
    StartTheDumpWriter(executable);
    if (s_WriterProcess == nullptr)
        BuildWriterNotStartedLine();
    ParkWatchdog();
    s_PreviousFilter = ::SetUnhandledExceptionFilter(ReportUnhandledFault);
    return true;
}

[[maybe_unused]] const bool kFaultReportInstalled = InstallFaultReport();
} // namespace

namespace GameEngine::TestUtils
{
std::chrono::milliseconds FaultReportTimeLimitFor(const wchar_t* value)
{
    // 0 would end the process before the line reaches the disk; a larger value, or one that the parse saturates, would
    // lengthen the limit or make it INFINITE.
    unsigned long milliseconds = 0;
    if (!ParseMilliseconds(value, milliseconds) || milliseconds == 0 ||
        milliseconds > static_cast<unsigned long>(kReportTimeLimit.count()))
        return kReportTimeLimit;
    return std::chrono::milliseconds(milliseconds);
}

std::uint32_t FaultDumpWriterProcessId()
{
    return s_WriterProcess != nullptr ? ::GetProcessId(s_WriterProcess) : 0;
}
} // namespace GameEngine::TestUtils

#endif // defined(GE_LOGGER_LINKED)
