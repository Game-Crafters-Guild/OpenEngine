#pragma once

// The memory that a Windows test process shares with its dump writer (TestProcessFaultDumpWriter_Win32.cpp). It is in
// the test process. The writer reads and writes it with ReadProcessMemory and WriteProcessMemory, so the test process
// takes no lock and allocates nothing when it hands a fault to the writer.

#include <cstdint>

namespace GameEngine::TestUtils
{

/// The frames that the report walks from the context of the fault.
constexpr int kFaultFrameCapacity = 48;
/// The longest symbol name that the writer gives for a frame, with its null.
constexpr int kFaultSymbolNameCapacity = 256;
/// The longest path that the wide system calls accept, in characters, with its null.
constexpr std::uint32_t kFaultPathCapacity = 32768;
/// The file name of the dump writer, beside the test executable.
constexpr const wchar_t* kFaultDumpWriterFile = L"TestProcessFaultDumpWriter.exe";

/// The exit codes of the dump writer's start step when it starts no writer.
constexpr std::uint32_t kFaultDumpWriterExitUsage = 2;
constexpr std::uint32_t kFaultDumpWriterExitSystemError = 3;
/// The share has a size other than the writer's FaultShare: the test process and the writer are of different builds.
constexpr std::uint32_t kFaultDumpWriterExitOtherBuild = 4;

/// The process id of the dump writer that the fault report of this process started; 0 when it started none.
std::uint32_t FaultDumpWriterProcessId();

/// What the writer did with the dump.
enum class FaultDumpOutcome : std::uint32_t
{
    /// The writer did not finish the dump.
    Pending,
    Written,
    /// The writer deleted the file of the failed dump; DumpError holds the system error.
    NotWritten,
};

/// Handle values are values in the test process. Addresses are addresses in the test process.
struct FaultShare
{
    /// The writer reads this field first and refuses a share of another size: its other fields can be at other
    /// offsets.
    std::uint32_t Size = sizeof(FaultShare);

    // Set by the test process before it starts the writer.
    std::uint64_t FaultEvent = 0;
    std::uint64_t DumpDoneEvent = 0;
    std::uint64_t NamesDoneEvent = 0;
    /// The wide path of the dump, and its length in characters without the null. Length 0: no dump. The writer
    /// writes no dump for a length above kFaultPathCapacity - 1.
    std::uint64_t DumpPath = 0;
    std::uint32_t DumpPathLength = 0;
    /// After this time from the fault, the writer ends the test process, also when the report has not ended.
    std::uint32_t TimeLimitMilliseconds = 0;

    // Set by the step that starts the writer: the writer's process, with SYNCHRONIZE access.
    std::uint64_t WriterProcess = 0;

    // Set by the test process at the fault, before it sets FaultEvent.
    std::uint32_t FaultCode = 0;
    std::uint32_t FaultingThread = 0;
    /// The EXCEPTION_POINTERS of the fault.
    std::uint64_t ExceptionPointers = 0;
    /// The time of the fault, as GetSystemTimePreciseAsFileTime gives it.
    std::int64_t FaultTime = 0;
    /// The standard error of the test process at the fault.
    std::uint64_t StandardError = 0;
    std::int32_t FrameCount = 0;
    std::uint64_t Frames[kFaultFrameCapacity] = {};

    // Set by the writer before it sets DumpDoneEvent.
    FaultDumpOutcome DumpOutcome = FaultDumpOutcome::Pending;
    std::uint32_t DumpError = 0;
    std::uint64_t DumpBytes = 0;

    // Set by the writer before it sets NamesDoneEvent. NamesFound is false when the writer cannot read symbols; a frame
    // without a known symbol has an empty name.
    std::uint32_t NamesFound = 0;
    std::uint64_t Displacements[kFaultFrameCapacity] = {};
    char Names[kFaultFrameCapacity][kFaultSymbolNameCapacity] = {};
};

} // namespace GameEngine::TestUtils
