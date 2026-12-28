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
/// The dump needs the heap of this process: when a stopped thread holds the heap lock, it waits without end. Write the
/// dump of a faulting process from another process (WriteCrashDumpOfProcess) when that can occur.
CrashDumpResult WriteCrashDump(const std::filesystem::path& file, _EXCEPTION_POINTERS* exception,
                               CrashDumpMemory memory);

/// Another process that WriteCrashDumpOfProcess() dumps, and its fault.
struct CrashDumpTarget
{
    /// A handle of the process with PROCESS_QUERY_INFORMATION and PROCESS_VM_READ access. With PROCESS_DUP_HANDLE
    /// access, the dump also holds the handles of the process.
    void* Process = nullptr;
    uint32_t ProcessId = 0;
    /// The thread of the fault, and the address of its EXCEPTION_POINTERS in the memory of the process. 0 and 0 for a
    /// dump without a fault.
    uint32_t ThreadId = 0;
    uint64_t ExceptionPointers = 0;
};

/// Writes a minidump of another process to `file`, as WriteCrashDump() does for this process. The dump takes no lock of
/// the other process, so a thread there that holds its heap lock or its loader lock cannot block the dump.
CrashDumpResult WriteCrashDumpOfProcess(const std::filesystem::path& file, const CrashDumpTarget& target,
                                        CrashDumpMemory memory);
} // namespace Logger
#endif
