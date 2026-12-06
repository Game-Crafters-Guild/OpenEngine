#pragma once

// The crash dump writer of the process's DbgHelp session (Backtrace.h). A header of its own, so that Logger.h, which
// every source includes, does not include <filesystem>.
#if defined(_WIN32)
#include <cstdint>
#include <filesystem>

struct _EXCEPTION_POINTERS;

namespace Logger
{
/// What WriteCrashDump() did.
enum class CrashDumpOutcome : uint8_t
{
    Written,
    /// The file could not be created; SystemError holds the cause.
    FileNotCreated,
    /// The file exists but the dump failed; SystemError holds the cause.
    DumpNotWritten,
};

/// How much of the process a dump holds.
enum class CrashDumpMemory : uint8_t
{
    /// The thread stacks, the memory they point to, the data segments, the handles and the thread information.
    Referenced,
    /// All memory in a Debug build, so that a debugger can read the heap; Referenced in the other configurations.
    AllInDebugBuilds,
};

struct CrashDumpResult
{
    CrashDumpOutcome Outcome;
    /// The system error code of the failed step; 0 when Outcome is Written.
    uint32_t SystemError = 0;
};

/// Writes a minidump of this process to `file` (replaced if it exists; the folder must exist) for `exception`, or for the
/// calling point when nullptr. It creates no folder, logs nothing and never waits for DbgHelpMutex(), which the caller
/// must not hold. DbgHelp is not thread-safe: while another thread is in DbgHelp, the dump can fail or wait without end.
CrashDumpResult WriteCrashDump(const std::filesystem::path& file, _EXCEPTION_POINTERS* exception,
                               CrashDumpMemory memory);
} // namespace Logger
#endif
