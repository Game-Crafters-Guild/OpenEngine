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
#endif

struct BacktraceFrame
{
    std::uintptr_t Address = 0;
    std::string Module;
    std::string Symbol;  // demangled when possible
    std::string File;    // empty if resolution is unavailable on this platform
    int Line = 0;
};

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
#endif

} // namespace Logger
