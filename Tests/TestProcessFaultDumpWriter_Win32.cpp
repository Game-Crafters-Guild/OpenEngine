// The dump writer of a Windows test process (TestProcessFaultReport_Win32.cpp). The test process starts it at program
// start. At a fault, the writer writes the dump of the test process from outside: the dump then needs no lock of the
// test process, and a stopped thread that holds the heap lock cannot block it. Then it names the frames of the fault.
// When the report has not ended at the time limit, the writer ends the test process with the code of the fault.
//
//   detach <test process id> <share address>  starts the writer and ends: the writer is no child of the test process.
//   write <test process handle> <share address>  the writer; the handle is inherited from the detach step.
#include "Logger/Backtrace.h"
#include "Logger/CrashDump.h"

#include "TestProcessFaultShare.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <DbgHelp.h>
#pragma comment(lib, "dbghelp.lib")

namespace
{
using GameEngine::TestUtils::FaultDumpOutcome;
using GameEngine::TestUtils::FaultShare;
using GameEngine::TestUtils::kFaultPathCapacity;
using GameEngine::TestUtils::kFaultSymbolNameCapacity;

// The access that the writer needs to the test process: the dump reads its memory, threads and handles; the writer
// writes the results into the share, waits for the end and can end the process.
constexpr DWORD kTestProcessAccess = PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_VM_WRITE |
                                     PROCESS_VM_OPERATION | PROCESS_DUP_HANDLE | PROCESS_TERMINATE | SYNCHRONIZE;
// After the report's time limit, the watchdog in the test process ends it. The writer ends it only when that watchdog
// cannot run.
constexpr DWORD kWatchdogGraceMilliseconds = 5000;
// How long the writer waits for its dump step after it ends the test process: a dump of an ended process fails at
// once, and the step then deletes the file.
constexpr DWORD kDumpStepEndMilliseconds = 30000;
// The system time counts in 100 ns units.
constexpr std::int64_t kSystemTimeUnitsPerMillisecond = 10000;
constexpr int kExitUsage = static_cast<int>(GameEngine::TestUtils::kFaultDumpWriterExitUsage);
constexpr int kExitSystemError = static_cast<int>(GameEngine::TestUtils::kFaultDumpWriterExitSystemError);
constexpr int kExitOtherBuild = static_cast<int>(GameEngine::TestUtils::kFaultDumpWriterExitOtherBuild);

HANDLE s_TestProcess = nullptr;
std::uint64_t s_ShareAddress = 0;
FaultShare s_Share;

// The address in the test process of the share field at `offset`.
LPVOID FieldAddress(std::size_t offset)
{
    return reinterpret_cast<LPVOID>(s_ShareAddress + offset);
}

bool WriteField(std::size_t offset, const void* value, std::size_t size)
{
    return ::WriteProcessMemory(s_TestProcess, FieldAddress(offset), value, size, nullptr) != FALSE;
}

// 0 when the share in the test process has the size of this writer's FaultShare, else the exit code: a share of another
// build has its fields at other offsets, so the writer reads nothing more from it.
int CheckShareSize()
{
    std::uint32_t size = 0;
    if (!::ReadProcessMemory(s_TestProcess, FieldAddress(offsetof(FaultShare, Size)), &size, sizeof(size), nullptr))
        return kExitSystemError;
    return size == sizeof(FaultShare) ? 0 : kExitOtherBuild;
}

// Reads the share from the test process into s_Share; 0, else the exit code.
int ReadShare()
{
    if (const int refused = CheckShareSize(); refused != 0)
        return refused;
    if (!::ReadProcessMemory(s_TestProcess, FieldAddress(0), &s_Share, sizeof(s_Share), nullptr))
        return kExitSystemError;
    return 0;
}

// A handle of this process for the handle `value` of the test process; null when the test process has none.
HANDLE DuplicateFromTestProcess(std::uint64_t value)
{
    HANDLE local = nullptr;
    if (!::DuplicateHandle(s_TestProcess, reinterpret_cast<HANDLE>(value), ::GetCurrentProcess(), &local, 0, FALSE,
                           DUPLICATE_SAME_ACCESS))
        return nullptr;
    return local;
}

void SignalTestProcessEvent(std::uint64_t value)
{
    const HANDLE event = DuplicateFromTestProcess(value);
    if (event == nullptr)
        return;
    ::SetEvent(event);
    ::CloseHandle(event);
}

std::int64_t SystemTimeNow()
{
    FILETIME now{};
    ::GetSystemTimePreciseAsFileTime(&now);
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime);
}

// The dump's path, or empty. A length past the cap is no path that the system takes.
std::filesystem::path ReadDumpPath()
{
    if (s_Share.DumpPathLength == 0 || s_Share.DumpPathLength >= kFaultPathCapacity)
        return {};
    std::wstring path(s_Share.DumpPathLength, L'\0');
    if (!::ReadProcessMemory(s_TestProcess, reinterpret_cast<LPCVOID>(s_Share.DumpPath), path.data(),
                             path.size() * sizeof(wchar_t), nullptr))
        return {};
    return std::filesystem::path(std::move(path));
}

// Writes the dump and reports the outcome to the test process. A dump that fails leaves no file.
void WriteDump()
{
    const std::filesystem::path file = ReadDumpPath();
    if (file.empty())
    {
        s_Share.DumpOutcome = FaultDumpOutcome::NotWritten;
        s_Share.DumpError = ERROR_PATH_NOT_FOUND;
    }
    else
    {
        std::error_code error;
        std::filesystem::create_directories(file.parent_path(), error);
        const Logger::CrashDumpTarget target{s_TestProcess, ::GetProcessId(s_TestProcess), s_Share.FaultingThread,
                                             s_Share.ExceptionPointers};
        const Logger::CrashDumpResult result =
            Logger::WriteCrashDumpOfProcess(file, target, Logger::CrashDumpMemory::Referenced);
        if (result.Outcome == Logger::CrashDumpOutcome::Written)
        {
            s_Share.DumpOutcome = FaultDumpOutcome::Written;
            s_Share.DumpBytes = std::filesystem::file_size(file, error);
        }
        else
        {
            s_Share.DumpOutcome = FaultDumpOutcome::NotWritten;
            s_Share.DumpError = result.SystemError;
            std::filesystem::remove(file, error);
        }
    }
    WriteField(offsetof(FaultShare, DumpError), &s_Share.DumpError, sizeof(s_Share.DumpError));
    WriteField(offsetof(FaultShare, DumpBytes), &s_Share.DumpBytes, sizeof(s_Share.DumpBytes));
    WriteField(offsetof(FaultShare, DumpOutcome), &s_Share.DumpOutcome, sizeof(s_Share.DumpOutcome));
    SignalTestProcessEvent(s_Share.DumpDoneEvent);
}

// Names each frame of the fault from the symbols of the test process and reports the names to the test process.
void NameFrames()
{
    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + kFaultSymbolNameCapacity];
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
    {
        const std::lock_guard<std::mutex> lock(Logger::DbgHelpMutex());
        if (Logger::StartDbgHelpSession(s_TestProcess))
        {
            s_Share.NamesFound = 1;
            const int frameCount = std::clamp(s_Share.FrameCount, 0, GameEngine::TestUtils::kFaultFrameCapacity);
            for (int index = 0; index < frameCount; ++index)
            {
                symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
                symbol->MaxNameLen = kFaultSymbolNameCapacity - 1;
                DWORD64 displacement = 0;
                if (::SymFromAddr(s_TestProcess, s_Share.Frames[index], &displacement, symbol))
                {
                    std::snprintf(s_Share.Names[index], kFaultSymbolNameCapacity, "%s", symbol->Name);
                    s_Share.Displacements[index] = displacement;
                }
            }
            ::SymCleanup(s_TestProcess);
        }
    }
    WriteField(offsetof(FaultShare, Displacements), s_Share.Displacements, sizeof(s_Share.Displacements));
    WriteField(offsetof(FaultShare, Names), s_Share.Names, sizeof(s_Share.Names));
    WriteField(offsetof(FaultShare, NamesFound), &s_Share.NamesFound, sizeof(s_Share.NamesFound));
    SignalTestProcessEvent(s_Share.NamesDoneEvent);
}

DWORD WINAPI WriteDumpThenNameFrames(void*)
{
    WriteDump();
    NameFrames();
    return 0;
}

// Ends the test process with the code of its fault, after one line on its standard error.
void EndTheTestProcess()
{
    constexpr char kLine[] = "[CRASH] The report did not end in its time limit; the dump writer ends the process.\n";
    if (const HANDLE standardError = DuplicateFromTestProcess(s_Share.StandardError))
    {
        DWORD written = 0;
        ::WriteFile(standardError, kLine, sizeof(kLine) - 1, &written, nullptr);
        ::CloseHandle(standardError);
    }
    ::TerminateProcess(s_TestProcess, s_Share.FaultCode);
}

// The milliseconds until the writer ends the test process: the report's time limit and a grace from the fault.
DWORD MillisecondsToTheEnd()
{
    const std::int64_t deadline = s_Share.FaultTime +
                                  (static_cast<std::int64_t>(s_Share.TimeLimitMilliseconds) + kWatchdogGraceMilliseconds) *
                                      kSystemTimeUnitsPerMillisecond;
    const std::int64_t left = (deadline - SystemTimeNow()) / kSystemTimeUnitsPerMillisecond;
    return left > 0 ? static_cast<DWORD>(left) : 0;
}

int Write(HANDLE testProcess, std::uint64_t shareAddress)
{
    s_TestProcess = testProcess;
    s_ShareAddress = shareAddress;
    if (const int refused = ReadShare(); refused != 0)
        return refused;
    const HANDLE fault = DuplicateFromTestProcess(s_Share.FaultEvent);
    if (fault == nullptr)
        return kExitSystemError;
    const HANDLE waits[] = {fault, s_TestProcess};
    // The test process ended without a fault.
    if (::WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0)
        return 0;
    if (const int refused = ReadShare(); refused != 0)
        return refused;

    const HANDLE step = ::CreateThread(nullptr, 0, WriteDumpThenNameFrames, nullptr, 0, nullptr);
    if (step == nullptr)
    {
        SignalTestProcessEvent(s_Share.DumpDoneEvent);
        SignalTestProcessEvent(s_Share.NamesDoneEvent);
    }
    if (::WaitForSingleObject(s_TestProcess, MillisecondsToTheEnd()) == WAIT_TIMEOUT)
        EndTheTestProcess();
    if (step != nullptr)
    {
        ::WaitForSingleObject(step, kDumpStepEndMilliseconds);
        ::CloseHandle(step);
    }
    return 0;
}

// Puts a handle of the test process for `writer` in the share, so that the test process sees when the writer ends.
bool GiveTheWriterToTheTestProcess(HANDLE writer)
{
    HANDLE writerInTestProcess = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), writer, s_TestProcess, &writerInTestProcess,
                           SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0))
        return false;
    const std::uint64_t value = reinterpret_cast<std::uintptr_t>(writerInTestProcess);
    return WriteField(offsetof(FaultShare, WriterProcess), &value, sizeof(value));
}

// Starts the writer for the test process `processId` with the test process's handle as the writer's one inherited
// handle, gives the test process the writer's handle, and returns.
int Detach(DWORD processId, std::uint64_t shareAddress)
{
    const HANDLE testProcess = ::OpenProcess(kTestProcessAccess, TRUE, processId);
    if (testProcess == nullptr)
        return kExitSystemError;
    s_TestProcess = testProcess;
    s_ShareAddress = shareAddress;
    if (const int refused = CheckShareSize(); refused != 0)
        return refused;
    std::wstring self(kFaultPathCapacity, L'\0');
    const DWORD length = ::GetModuleFileNameW(nullptr, self.data(), kFaultPathCapacity);
    if (length == 0 || length >= kFaultPathCapacity)
        return kExitSystemError;
    self.resize(length);
    std::wstring commandLine = L"\"" + self + L"\" write " +
                               std::to_wstring(reinterpret_cast<std::uintptr_t>(testProcess)) + L" " +
                               std::to_wstring(shareAddress);

    SIZE_T attributeBytes = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    // Whole 8-byte words: the list holds pointers.
    std::vector<std::uint64_t> attributeStorage((attributeBytes + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
    HANDLE inherited = testProcess;
    if (!::InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes) ||
        !::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherited, sizeof(inherited),
                                     nullptr, nullptr))
        return kExitSystemError;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION writer{};
    const BOOL started = ::CreateProcessW(self.c_str(), commandLine.data(), nullptr, nullptr, TRUE,
                                          CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                          &startup.StartupInfo, &writer);
    ::DeleteProcThreadAttributeList(attributes);
    if (!started)
        return kExitSystemError;
    ::CloseHandle(writer.hThread);

    const bool given = GiveTheWriterToTheTestProcess(writer.hProcess);
    if (!given)
        ::TerminateProcess(writer.hProcess, kExitSystemError);
    ::CloseHandle(writer.hProcess);
    ::CloseHandle(testProcess);
    return given ? 0 : kExitSystemError;
}

bool ParseNumber(const wchar_t* text, std::uint64_t& value)
{
    wchar_t* end = nullptr;
    value = std::wcstoull(text, &end, 10);
    return end != text && *end == L'\0';
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    // No system dialog when the writer itself faults: the test process then reports that the writer ended.
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    std::uint64_t first = 0;
    std::uint64_t shareAddress = 0;
    if (argc != 4 || !ParseNumber(argv[2], first) || !ParseNumber(argv[3], shareAddress))
        return kExitUsage;
    if (std::wcscmp(argv[1], L"detach") == 0)
        return Detach(static_cast<DWORD>(first), shareAddress);
    if (std::wcscmp(argv[1], L"write") == 0)
        return Write(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(first)), shareAddress);
    return kExitUsage;
}
