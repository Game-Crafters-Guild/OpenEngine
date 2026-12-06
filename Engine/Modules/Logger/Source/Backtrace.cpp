#include "Logger/Backtrace.h"
#include "Logger/CrashDump.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

#if defined(__APPLE__) || defined(__linux__)
#include <cxxabi.h>
#include <dlfcn.h>
#include <execinfo.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#endif

namespace Logger
{

namespace
{

#if defined(__APPLE__) || defined(__linux__)

// backtrace_symbols lines on Apple look like:
//   "3   Editor                              0x0000000100001234 _ZN9GameEngine3BarEv + 36"
// On Linux they look like:
//   "./Editor(_ZN9GameEngine3BarEv+0x24) [0x100001234]"
// We best-effort parse a human-friendly {module, symbol} pair and demangle.
std::string DemangleIfCxx(const char* mangled)
{
    if (!mangled || !*mangled)
        return {};
    int status = 0;
    char* demangled = abi::__cxa_demangle(mangled, nullptr, nullptr, &status);
    if (status == 0 && demangled)
    {
        std::string out(demangled);
        std::free(demangled);
        return out;
    }
    if (demangled)
        std::free(demangled);
    return std::string(mangled);
}

void ParseSymbolLineApple(const char* line, BacktraceFrame& out)
{
    // skip leading frame index and whitespace
    const char* p = line;
    while (*p && *p == ' ') ++p;
    while (*p && *p >= '0' && *p <= '9') ++p;
    while (*p && *p == ' ') ++p;

    // module name (non-space run)
    const char* moduleStart = p;
    while (*p && *p != ' ') ++p;
    if (p > moduleStart)
        out.Module.assign(moduleStart, p - moduleStart);
    while (*p && *p == ' ') ++p;

    // address
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
    {
        // already stored separately from backtrace() return
        while (*p && *p != ' ') ++p;
        while (*p && *p == ' ') ++p;
    }

    // symbol up to " + offset"
    const char* symStart = p;
    const char* plus = std::strstr(p, " + ");
    std::string mangled;
    if (plus)
        mangled.assign(symStart, plus - symStart);
    else
        mangled.assign(symStart);

    out.Symbol = DemangleIfCxx(mangled.c_str());
}

#endif

#if defined(_WIN32)

// Adds the folder of one module to the list when the list does not have it.
BOOL CALLBACK AppendModuleFolder(PCWSTR modulePath, DWORD64, ULONG, PVOID context)
{
    auto& folders = *static_cast<std::vector<std::filesystem::path>*>(context);
    std::filesystem::path folder = std::filesystem::path(modulePath).parent_path();
    if (folder.empty())
        return TRUE;
    if (std::find(folders.begin(), folders.end(), folder) == folders.end())
        folders.push_back(std::move(folder));
    return TRUE;
}

// The folders of the loaded modules as a DbgHelp search path.
std::wstring LoadedModuleSearchPath(HANDLE process)
{
    std::vector<std::filesystem::path> folders;
    EnumerateLoadedModulesW64(process, AppendModuleFolder, &folders);

    std::wstring searchPath;
    for (const std::filesystem::path& folder : folders)
    {
        if (!searchPath.empty())
            searchPath += L';';
        searchPath += folder.native();
    }
    return searchPath;
}

#if defined(_M_X64)
DWORD64 ProgramCounter(const CONTEXT& context)
{
    return context.Rip;
}

// A function with no unwind data is a leaf, or the target of a call through a bad pointer: the return address is on
// top of the stack.
void UnwindLeaf(CONTEXT& context)
{
    context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
    context.Rsp += sizeof(DWORD64);
}
#elif defined(_M_ARM64)
DWORD64 ProgramCounter(const CONTEXT& context)
{
    return context.Pc;
}

// A function with no unwind data is a leaf, or the target of a call through a bad pointer: the return address is in
// the link register.
void UnwindLeaf(CONTEXT& context)
{
    context.Pc = context.Lr;
}
#endif

// Unwinds `context` frame by frame into `frames`. `count` holds the frames found, also when an unwind step faults.
void WalkFromContext(CONTEXT& context, std::span<std::uint64_t> frames, int& count)
{
    while (static_cast<std::size_t>(count) < frames.size())
    {
        const DWORD64 programCounter = ProgramCounter(context);
        if (count > 0 && (programCounter == 0 || programCounter == frames[static_cast<std::size_t>(count - 1)]))
            return;
        frames[static_cast<std::size_t>(count)] = programCounter;
        ++count;

        DWORD64 imageBase = 0;
        const PRUNTIME_FUNCTION function = ::RtlLookupFunctionEntry(programCounter, &imageBase, nullptr);
        if (function == nullptr)
        {
            UnwindLeaf(context);
            continue;
        }
        void* handlerData = nullptr;
        DWORD64 establisherFrame = 0;
        ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, programCounter, function, &context, &handlerData,
                           &establisherFrame, nullptr);
    }
}

// All thread stacks, the memory they point to and the globals, without the size of all memory.
constexpr MINIDUMP_TYPE kReferencedMemoryDump = static_cast<MINIDUMP_TYPE>(
    MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithDataSegs | MiniDumpWithHandleData | MiniDumpWithThreadInfo |
    MiniDumpWithUnloadedModules);
#ifdef _DEBUG
constexpr MINIDUMP_TYPE kDebugBuildDump = static_cast<MINIDUMP_TYPE>(
    MiniDumpWithFullMemory | MiniDumpWithFullMemoryInfo | MiniDumpWithHandleData | MiniDumpWithThreadInfo |
    MiniDumpWithUnloadedModules);
#else
constexpr MINIDUMP_TYPE kDebugBuildDump = kReferencedMemoryDump;
#endif

#endif

} // namespace

std::mutex& DbgHelpMutex()
{
    static std::mutex s_Mutex;
    return s_Mutex;
}

#if defined(_WIN32)
void LoadDbgHelpModules()
{
    // Guarded by DbgHelpMutex(), which the caller holds.
    static bool s_Started = false;
    HANDLE process = GetCurrentProcess();
    const std::wstring searchPath = LoadedModuleSearchPath(process);
    if (!s_Started)
    {
        s_Started = true;
        // SYMOPT_IGNORE_CVREC: a module with no PDB in the search path gets export names only.
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_IGNORE_CVREC);
        if (SymInitializeW(process, searchPath.c_str(), TRUE))
            return;
    }
    SymSetSearchPathW(process, searchPath.c_str());
    SymRefreshModuleList(process);
}
#endif

std::vector<BacktraceFrame> CaptureBacktrace(int maxFrames, int skipFrames)
{
    std::vector<BacktraceFrame> out;
    if (maxFrames <= 0)
        return out;
    if (skipFrames < 0)
        skipFrames = 0;

#if defined(__APPLE__) || defined(__linux__)
    // Add 2 extra slots so we can reliably skip CaptureBacktrace itself.
    const int alloc = std::min(maxFrames + skipFrames + 2, 256);
    void* addrs[256];
    int captured = ::backtrace(addrs, alloc);
    if (captured <= 0)
        return out;

    // Always skip this function's own frame.
    const int skip = std::min(captured, skipFrames + 1);
    const int start = skip;
    const int count = std::min(captured - start, maxFrames);
    if (count <= 0)
        return out;

    char** symbols = ::backtrace_symbols(addrs + start, count);
    out.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        BacktraceFrame f;
        f.Address = reinterpret_cast<std::uintptr_t>(addrs[start + i]);

        if (symbols && symbols[i])
        {
#if defined(__APPLE__)
            ParseSymbolLineApple(symbols[i], f);
#else
            // Linux: fall back to raw symbol line for now.
            f.Symbol = symbols[i];
#endif
        }

        // Resolve module name via dladdr if not set yet.
        if (f.Module.empty())
        {
            Dl_info info{};
            if (dladdr(addrs[start + i], &info) && info.dli_fname)
            {
                const char* base = std::strrchr(info.dli_fname, '/');
                f.Module = base ? std::string(base + 1) : std::string(info.dli_fname);
            }
        }

        out.push_back(std::move(f));
    }
    if (symbols)
        std::free(symbols);
    return out;

#elif defined(_WIN32)
    // dbghelp is process-global and single-threaded; every call below (init,
    // SymFromAddr, SymGetLineFromAddr64) holds the shared mutex so concurrent
    // Error-log backtraces and the hang watchdog's stack walks serialize.
    std::lock_guard<std::mutex> dbghelpLock(DbgHelpMutex());

    static std::atomic<bool> s_symInitialized{false};
    HANDLE process = GetCurrentProcess();
    if (!s_symInitialized.exchange(true))
        LoadDbgHelpModules();

    void* addrs[128];
    const int alloc = std::min(maxFrames + skipFrames + 1, 128);
    USHORT captured = CaptureStackBackTrace(static_cast<DWORD>(skipFrames + 1), static_cast<DWORD>(alloc), addrs, nullptr);
    const int count = std::min<int>(captured, maxFrames);
    out.reserve(static_cast<size_t>(count));

    alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 512];
    SYMBOL_INFO* symbol = reinterpret_cast<SYMBOL_INFO*>(symBuf);
    symbol->MaxNameLen = 511;
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);

    for (int i = 0; i < count; ++i)
    {
        BacktraceFrame f;
        f.Address = reinterpret_cast<std::uintptr_t>(addrs[i]);

        if (SymFromAddr(process, static_cast<DWORD64>(f.Address), nullptr, symbol))
            f.Symbol = symbol->Name;

        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD disp = 0;
        if (SymGetLineFromAddr64(process, static_cast<DWORD64>(f.Address), &disp, &line))
        {
            if (line.FileName)
                f.File = line.FileName;
            f.Line = static_cast<int>(line.LineNumber);
        }

        HMODULE mod = nullptr;
        if (GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(addrs[i]), &mod))
        {
            char modName[MAX_PATH];
            if (GetModuleFileNameA(mod, modName, MAX_PATH))
            {
                const char* base = std::strrchr(modName, '\\');
                f.Module = base ? std::string(base + 1) : std::string(modName);
            }
        }

        out.push_back(std::move(f));
    }
    return out;

#else
    (void)maxFrames;
    (void)skipFrames;
    return out;
#endif
}

#if defined(_WIN32)
// The header names the type by its tag, so that it needs no system header.
static_assert(std::is_same_v<CONTEXT, _CONTEXT>, "Backtrace.h declares CaptureBacktraceFromContext with _CONTEXT");

int CaptureBacktraceFromContext(_CONTEXT& context, std::span<std::uint64_t> frames)
{
    int count = 0;
    __try
    {
        WalkFromContext(context, frames, count);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return count;
}

CrashDumpResult WriteCrashDump(const std::filesystem::path& file, _EXCEPTION_POINTERS* exception,
                               CrashDumpMemory memory)
{
    const MINIDUMP_TYPE dumpType =
        memory == CrashDumpMemory::AllInDebugBuilds ? kDebugBuildDump : kReferencedMemoryDump;
    const HANDLE handle =
        ::CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {CrashDumpOutcome::FileNotCreated, static_cast<uint32_t>(::GetLastError())};

    MINIDUMP_EXCEPTION_INFORMATION exceptionInfo{};
    exceptionInfo.ThreadId = ::GetCurrentThreadId();
    exceptionInfo.ExceptionPointers = exception;
    exceptionInfo.ClientPointers = FALSE;

    // A fault handler must not wait: a thread that holds the lock can be the one that faulted.
    std::mutex& dbgHelp = DbgHelpMutex();
    const bool locked = dbgHelp.try_lock();
    const BOOL written = ::MiniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), handle, dumpType,
                                             exception ? &exceptionInfo : nullptr, nullptr, nullptr);
    const DWORD error = written ? ERROR_SUCCESS : ::GetLastError();
    if (locked)
        dbgHelp.unlock();
    ::CloseHandle(handle);

    if (!written)
        return {CrashDumpOutcome::DumpNotWritten, static_cast<uint32_t>(error)};
    return {CrashDumpOutcome::Written, 0};
}
#endif

} // namespace Logger
