#pragma once

#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#if defined(_WIN32)
struct _CONTEXT;
#endif

namespace Logger
{

// Process-wide mutex of every DbgHelp user (dbghelp.dll is process-global and not thread-safe): CaptureBacktrace below
// takes it, WriteCrashDump (CrashDump.h) only tries it, and the editor's hang watchdog takes it before it suspends the
// main thread, so that it never walks against a DbgHelp state that is half changed.
std::mutex& DbgHelpMutex();

#if defined(_WIN32)
// Starts the DbgHelp session of the process on the first call and refreshes its
// module list on each later call. DbgHelp reads a PDB only from the folders of the
// loaded modules, never from the PDB path in a binary. The caller holds DbgHelpMutex().
void LoadDbgHelpModules();

// Starts a DbgHelp session for `process` with the options and the search path of the session of LoadDbgHelpModules().
// For another process, `process` is a handle with PROCESS_QUERY_INFORMATION and PROCESS_VM_READ access, and the caller
// ends the session with SymCleanup. The caller holds DbgHelpMutex(). False when DbgHelp refuses the session.
bool StartDbgHelpSession(void* process);
#endif

struct BacktraceFrame
{
    std::uintptr_t Address = 0;
    std::string Module;
    std::string Symbol;  // demangled when possible
    std::string File;    // UTF-8 with '/'; empty if resolution is unavailable on this platform
    int Line = 0;
};

/// Returns the readable C++ name of a mangled symbol or of a std::type_info name. On macOS and Linux it demangles
/// the Itanium name. MSVC names are readable already and come back as they are, as does text that is not mangled.
/// Returns empty text for null or empty input.
std::string DemangleSymbol(const char* symbol);

// Captures a C++ callstack on the calling thread.
// maxFrames: upper bound on number of returned frames.
// skipFrames: number of top frames to drop (use to hide the logger/plumbing frames).
// Thread-safe. Returns empty on unsupported platforms.
std::vector<BacktraceFrame> CaptureBacktrace(int maxFrames = 32, int skipFrames = 0);

#if defined(_WIN32)
/// Writes the program counters of the stack that `context` holds into `frames`, from the innermost frame outward, and
/// returns their count. It unwinds `context` in place with the unwind data of each module: no DbgHelp, no lock and no
/// allocation, so a fault handler can call it. A walk that faults on a damaged stack returns the frames found before.
int CaptureBacktraceFromContext(_CONTEXT& context, std::span<std::uint64_t> frames);

/// The functions and source lines of a stack that a fault handler kept: `stack` has the instruction that failed first
/// and the return addresses of its callers after it. A function that the compiler put into its caller has a frame of
/// its own, before the caller's. The modules of the stack are still loaded.
std::vector<BacktraceFrame> ResolveBacktrace(std::span<const std::uint64_t> stack);
#endif

} // namespace Logger
