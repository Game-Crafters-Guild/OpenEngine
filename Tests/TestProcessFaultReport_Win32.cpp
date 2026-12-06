// Compiled into every Windows test executable whose link closure holds Logger (cmake/TestProcessFaultReport.cmake).
// A fault that no handler takes (on a thread the test framework does not guard, or outside a test body) writes one
// block to stderr and a dump to GE_TEST_CRASH_DUMP_DIR, or, when it is not set, to the folder that holds the process's
// temp root (Tests/TestTempRoot.cpp), else to its TEMP folder.
#if defined(GE_LOGGER_LINKED)

#include "Logger/Backtrace.h"
#include "Logger/CrashDump.h"
#include "Types/PathUtils.h"

#include "TestTempDir.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <DbgHelp.h>
#pragma comment(lib, "dbghelp.lib")

namespace
{
using Logger::CrashDumpOutcome;
using Logger::CrashDumpResult;

constexpr int kMaxFrames = 48;
// The longest path that the wide system calls accept, in characters.
constexpr DWORD kMaxExecutablePath = 32768;
constexpr DWORD kMaxSymbolName = 255;
// How long a second faulting thread waits for the first thread's report before it ends the process.
constexpr std::chrono::seconds kSecondFaultWait{60};
constexpr DWORD kHeapCorruptionCode = 0xC0000374;
constexpr DWORD kCppExceptionCode = 0xE06D7363;
constexpr const wchar_t* kDumpFolderVariable = L"GE_TEST_CRASH_DUMP_DIR";
constexpr const wchar_t* kDeathTestChildFlag = L"--gtest_internal_run_death_test";

// The dump's place, built once at start so that the filter allocates no path. Never destroyed: a fault
// during static destruction still finds it.
struct DumpPlace
{
    std::filesystem::path Folder;
    std::filesystem::path File;
    std::string FileUtf8;
};
DumpPlace* s_DumpPlace = nullptr;

LPTOP_LEVEL_EXCEPTION_FILTER s_PreviousFilter = nullptr;

// The thread that writes the report, 0 before the first fault. Only that thread uses the buffers below,
// which are static so that a stack that is used up still has room for the report.
std::atomic<DWORD> s_ReportingThread{0};
std::atomic<DWORD> s_FirstCode{0};
char s_Line[1024];
CONTEXT s_Walk;
std::uint64_t s_Frames[kMaxFrames];
int s_FrameCount = 0;
wchar_t s_ModulePath[MAX_PATH];
char s_ModuleName[MAX_PATH];
alignas(SYMBOL_INFO) char s_SymbolStorage[sizeof(SYMBOL_INFO) + kMaxSymbolName + 1];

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

// Starts the process's DbgHelp session, or brings its module list up to date. The caller holds DbgHelpMutex().
bool LoadSymbolsGuarded()
{
    __try
    {
        Logger::LoadDbgHelpModules();
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// The name of the symbol at or before `address`, and the distance from it, or nullptr when no symbol is known. A module
// without a symbol file gives its nearest export. The caller holds DbgHelpMutex().
const char* FindSymbolGuarded(DWORD64 address, DWORD64& displacement)
{
    __try
    {
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(s_SymbolStorage);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = kMaxSymbolName;
        return ::SymFromAddr(::GetCurrentProcess(), address, &displacement, symbol) ? symbol->Name : nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

// One line per frame: the module and the offset in it. No DbgHelp, so it needs no lock and little stack.
void WriteFrames()
{
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] Frames:");
    for (int index = 0; index < s_FrameCount; ++index)
    {
        const DWORD64 address = s_Frames[index];
        DWORD64 base = 0;
        if (FindModuleGuarded(address, base))
            WriteLine(s_Line, sizeof(s_Line), "[CRASH]   #%d %s+0x%llX", index, s_ModuleName,
                      static_cast<unsigned long long>(address - base));
        else
            WriteLine(s_Line, sizeof(s_Line), "[CRASH]   #%d 0x%llX (no module)", index,
                      static_cast<unsigned long long>(address));
    }
}

// The frames again with their symbol names, after the dump: a symbol file can be large, and its load must not delay
// the dump. Nothing when another thread, or the faulting one, holds the DbgHelp lock.
void WriteNamedFrames()
{
    std::mutex& dbgHelp = Logger::DbgHelpMutex();
    if (!dbgHelp.try_lock())
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Frames with symbol names: none, the DbgHelp lock is held");
        return;
    }
    if (LoadSymbolsGuarded())
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Frames with symbol names:");
        for (int index = 0; index < s_FrameCount; ++index)
        {
            DWORD64 displacement = 0;
            const char* symbol = FindSymbolGuarded(s_Frames[index], displacement);
            WriteLine(s_Line, sizeof(s_Line), "[CRASH]   #%d %s+0x%llX", index, symbol ? symbol : "?",
                      static_cast<unsigned long long>(displacement));
        }
    }
    dbgHelp.unlock();
}

CrashDumpResult WriteDumpGuarded(EXCEPTION_POINTERS* exception)
{
    __try
    {
        ::CreateDirectoryW(s_DumpPlace->Folder.c_str(), nullptr);
        return Logger::WriteCrashDump(s_DumpPlace->File, exception, Logger::CrashDumpMemory::Referenced);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return {CrashDumpOutcome::DumpNotWritten, static_cast<uint32_t>(GetExceptionCode())};
    }
}

void WriteDump(EXCEPTION_POINTERS* exception)
{
    if (s_DumpPlace == nullptr)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump not written: no folder for it (set %ls)", kDumpFolderVariable);
        return;
    }
    const CrashDumpResult result = WriteDumpGuarded(exception);
    if (result.Outcome == CrashDumpOutcome::Written)
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump written: %s", s_DumpPlace->FileUtf8.c_str());
    else
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump not written: %s (error %lu)", s_DumpPlace->FileUtf8.c_str(),
                  static_cast<unsigned long>(result.SystemError));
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
    WriteHeader(*exception->ExceptionRecord);
    s_Walk = *exception->ContextRecord;
    s_FrameCount = Logger::CaptureBacktraceFromContext(s_Walk, s_Frames);
    WriteFrames();
    // A dump and the symbol names need more stack than a used-up stack has left: a fault there ends the process.
    if (code == EXCEPTION_STACK_OVERFLOW)
    {
        WriteLine(s_Line, sizeof(s_Line), "[CRASH] Dump not written: the stack of the thread is used up");
    }
    else
    {
        WriteDump(exception);
        WriteNamedFrames();
    }
    WriteLine(s_Line, sizeof(s_Line), "[CRASH] End of the fault report");
    return s_PreviousFilter ? s_PreviousFilter(exception) : EXCEPTION_CONTINUE_SEARCH;
}

// The dump's folder when GE_TEST_CRASH_DUMP_DIR is not set. A faulting process leaves its temp root, and the next test
// program that starts in the same temp folder removes it, so the dump goes to the folder that holds the root.
std::filesystem::path DefaultDumpFolder(std::error_code& error)
{
    const std::filesystem::path temp = std::filesystem::temp_directory_path(error);
    const std::filesystem::path folder = temp.has_filename() ? temp : temp.parent_path();
    if (GameEngine::TestUtils::ProcessIdOfTempRoot(GameEngine::PathToUtf8(folder.filename())))
        return folder.parent_path();
    return temp;
}

DumpPlace* BuildDumpPlace()
{
    std::error_code error;
    const wchar_t* folderValue = ::_wgetenv(kDumpFolderVariable);
    std::filesystem::path folder = folderValue != nullptr && folderValue[0] != L'\0'
                                       ? std::filesystem::path(folderValue)
                                       : DefaultDumpFolder(error);
    // The system's path of this executable: Platform, which names it too, is not in every test process.
    std::wstring executablePath(kMaxExecutablePath, L'\0');
    const DWORD length = ::GetModuleFileNameW(nullptr, executablePath.data(), kMaxExecutablePath);
    if (folder.empty() || error || length == 0 || length >= kMaxExecutablePath)
        return nullptr;
    executablePath.resize(length);
    const std::filesystem::path executable(executablePath);

    auto* place = new DumpPlace();
    place->File = folder / (executable.stem().native() + L"-" + std::to_wstring(::GetCurrentProcessId()) + L".dmp");
    place->Folder = std::move(folder);
    place->FileUtf8 = GameEngine::PathToUtf8(place->File);
    return place;
}

// A death-test child is meant to die: it writes no report and no dump.
bool InstallFaultReport()
{
    if (std::wcsstr(::GetCommandLineW(), kDeathTestChildFlag) != nullptr)
        return false;
    s_DumpPlace = BuildDumpPlace();
    s_PreviousFilter = ::SetUnhandledExceptionFilter(ReportUnhandledFault);
    return true;
}

[[maybe_unused]] const bool kFaultReportInstalled = InstallFaultReport();
} // namespace

#endif // defined(GE_LOGGER_LINKED)
