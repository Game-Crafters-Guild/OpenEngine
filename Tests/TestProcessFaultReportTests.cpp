// The fault report that every Windows test process carries (TestProcessFaultReport_Win32.cpp). The tests start
// FaultReportProbe, a test executable staged beside this one whose tests fault on threads that the test framework does
// not guard.
#include "Engine/Build/CancellableShellProcess.h"
#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include "TestProcessFaultReportTimeLimit.h"
#include "TestProcessFaultShare.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <DbgHelp.h>
#include <tlhelp32.h>

using GameEngine::TestUtils::FaultShare;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;

namespace
{
// The probe loads symbol files for its report; a hung probe would otherwise stall the suite.
constexpr std::chrono::seconds kProbeTimeout{120};

// The probe's fault on a thread, in its function of that name.
constexpr const char* kProbeFaultingFunction = "WriteThroughNullPointer";
constexpr const char* kFaultOnAThread = "FaultReportProbe.FaultsOnAThreadTheFrameworkDoesNotGuard";
constexpr const char* kStackUsedUp = "FaultReportProbe.UsesUpTheStackOfAThreadTheFrameworkDoesNotGuard";
// Three tests in order: the first starts a thread, the second runs when that thread faults, the third must never start.
constexpr const char* kFaultInALaterTest = "FaultReportProbeOnward.*";
constexpr const char* kTestAtTheFault = "FaultReportProbeOnward.RunsWhenTheThreadFaults";
constexpr const char* kTestThatStartsTheThread = "FaultReportProbeOnward.StartsAThreadThatFaultsInTheNextTest";
constexpr const char* kTestRunLine = "[ RUN      ] ";
// A fault while another thread holds a lock that the report needs.
constexpr const char* kHeapLockHeld = "FaultReportProbeLocks.FaultsWhileAThreadHoldsTheHeapLock";
constexpr const char* kLoaderLockHeld = "FaultReportProbeLocks.FaultsWhileAThreadHoldsTheLoaderLock";
constexpr const char* kHeapLockOfAWarmHeapHeld = "FaultReportProbeLocks.FaultsWhileAThreadHoldsTheHeapLockOfAWarmHeap";
// The report's time limit when the test waits for the dump: long enough for the dump on a loaded machine.
constexpr std::chrono::milliseconds kReportTimeLimitWithADump{30000};
// Past that time limit and the dump writer's grace: a probe that still runs then waits without end.
constexpr std::chrono::seconds kProbeTimeoutWithADump{60};
constexpr const char* kProbeXml = "probe.xml";
constexpr const char* kMarkerSuffix = ".crash.txt";
constexpr const char* kCyclesLine = "[CRASH] The thread used ";
constexpr const char* kDumpWrittenLine = "[CRASH] Dump written: ";
// The report's own time limit, which the test-only variable can only shorten.
constexpr std::chrono::milliseconds kReportTimeLimitDefault = std::chrono::seconds{180};
// The report's time limit in the tests: much shorter than the probe timeout.
constexpr std::chrono::milliseconds kReportTimeLimitInTests{2000};
// The stop of the other threads comes this long after the fault: after the test at the fault has ended, so a later
// test has started.
constexpr std::chrono::milliseconds kStopDelayPastTheNextTest{4000};
constexpr const char* kReportTimeLimitLine = "[CRASH] The report did not end in its time limit";
// The stop of the other threads comes this long after the fault: after the report's time limit in the tests.
constexpr std::chrono::milliseconds kStopDelayPastTheTimeLimit{10000};

// The dump files in `folder`.
std::vector<std::filesystem::path> DumpFiles(const std::filesystem::path& folder)
{
    std::vector<std::filesystem::path> dumps;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
    {
        if (entry.path().extension() == ".dmp")
            dumps.push_back(entry.path());
    }
    return dumps;
}

struct ProbeRun
{
    GameEngine::ShellProcessResult Result;
    std::vector<std::string> StdoutLines;
};

// FaultReportProbe, staged beside this executable.
std::filesystem::path ProbeExecutable()
{
    return GameEngine::Platform::GetExecutablePath().parent_path() / "FaultReportProbe.exe";
}

// The dump that the report names in `report`, or an empty path.
std::filesystem::path WrittenDump(const std::string& report)
{
    const std::size_t line = report.find(kDumpWrittenLine);
    if (line == std::string::npos)
        return {};
    const std::size_t begin = line + std::char_traits<char>::length(kDumpWrittenLine);
    const std::size_t end = report.find_first_of("\r\n", begin);
    return GameEngine::PathFromUtf8(report.substr(begin, end == std::string::npos ? end : end - begin));
}

// Runs FaultReportProbe with the arguments `arguments` and the environment edits `environment`, in
// `workingDirectory` (empty: this process's), and ends it after `timeout`.
ProbeRun RunProbe(std::vector<std::string> arguments, std::vector<GameEngine::Platform::EnvironmentEdit> environment,
                  std::filesystem::path workingDirectory = {}, std::chrono::seconds timeout = kProbeTimeout)
{
    GameEngine::ProcessLaunch launch;
    launch.Executable = GameEngine::PathToUtf8(ProbeExecutable());
    launch.Arguments = std::move(arguments);
    launch.Environment = std::move(environment);
    launch.WorkingDirectory = std::move(workingDirectory);

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    ProbeRun run;
    GameEngine::CancellableShellProcess process;
    run.Result = process.Run(
        launch, [deadline] { return std::chrono::steady_clock::now() > deadline; },
        [&run](const std::string& line) { run.StdoutLines.push_back(line); });
    return run;
}

// Runs the test `probeTest` of FaultReportProbe with its dumps sent to `dumpFolder`.
ProbeRun RunFaultReportProbe(const std::filesystem::path& dumpFolder, const std::string& probeTest)
{
    return RunProbe({"--gtest_filter=" + probeTest}, {{"GE_TEST_CRASH_DUMP_DIR", GameEngine::PathToUtf8(dumpFolder)}});
}

// Runs the tests of FaultReportProbeOnward with their dumps sent to `dumpFolder` and their XML record to `xml`.
ProbeRun RunFaultInALaterTest(const std::filesystem::path& dumpFolder, const std::filesystem::path& xml)
{
    return RunProbe(
        {"--gtest_filter=" + std::string(kFaultInALaterTest), "--gtest_output=xml:" + GameEngine::PathToUtf8(xml)},
        {{"GE_TEST_CRASH_DUMP_DIR", GameEngine::PathToUtf8(dumpFolder)}});
}

// The name in the last line of the test framework that says a test starts, or an empty string.
std::string LastTestThatStarted(const std::vector<std::string>& stdoutLines)
{
    std::string last;
    for (const std::string& line : stdoutLines)
    {
        const std::size_t run = line.find(kTestRunLine);
        if (run != std::string::npos)
            last = line.substr(run + std::char_traits<char>::length(kTestRunLine));
    }
    return last;
}

std::string ReadWholeFile(const std::filesystem::path& file)
{
    std::ifstream stream(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

// Runs the test `probeTest` of FaultReportProbeLocks with its dumps and its XML record in `folder`, and the report's
// time limit short: a report that waits for the held lock ends at the limit.
ProbeRun RunFaultWhileALockIsHeld(const std::filesystem::path& folder, const std::string& probeTest)
{
    return RunProbe(
        {"--gtest_filter=" + probeTest, "--gtest_output=xml:" + GameEngine::PathToUtf8(folder / kProbeXml)},
        {{"GE_TEST_CRASH_DUMP_DIR", GameEngine::PathToUtf8(folder)},
         {"GE_TEST_FAULT_REPORT_TIME_LIMIT_MS", std::to_string(kReportTimeLimitInTests.count())}});
}

// Runs the test `probeTest` of FaultReportProbeLocks with its dumps and its XML record in `folder`, and a time limit
// long enough for the dump.
ProbeRun RunFaultWithADumpWhileALockIsHeld(const std::filesystem::path& folder, const std::string& probeTest)
{
    return RunProbe(
        {"--gtest_filter=" + probeTest, "--gtest_output=xml:" + GameEngine::PathToUtf8(folder / kProbeXml)},
        {{"GE_TEST_CRASH_DUMP_DIR", GameEngine::PathToUtf8(folder)},
         {"GE_TEST_FAULT_REPORT_TIME_LIMIT_MS", std::to_string(kReportTimeLimitWithADump.count())}},
        {}, kProbeTimeoutWithADump);
}

// The fault that the exception stream of a dump holds. Found is false when the dump has no exception stream.
struct DumpFault
{
    bool Found = false;
    DWORD Code = 0;
    DWORD Thread = 0;
};

DumpFault ReadDumpFault(const std::filesystem::path& dump)
{
    DumpFault fault;
    const HANDLE file = ::CreateFileW(dump.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return fault;
    const HANDLE mapping = ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    void* const view = mapping != nullptr ? ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
    MINIDUMP_DIRECTORY* directory = nullptr;
    void* stream = nullptr;
    ULONG streamBytes = 0;
    if (view != nullptr && ::MiniDumpReadDumpStream(view, ExceptionStream, &directory, &stream, &streamBytes) &&
        streamBytes >= sizeof(MINIDUMP_EXCEPTION_STREAM))
    {
        const auto* exception = static_cast<const MINIDUMP_EXCEPTION_STREAM*>(stream);
        fault = {true, exception->ExceptionRecord.ExceptionCode, exception->ThreadId};
    }
    if (view != nullptr)
        ::UnmapViewOfFile(view);
    if (mapping != nullptr)
        ::CloseHandle(mapping);
    ::CloseHandle(file);
    return fault;
}

// The dump holds the probe's fault: an access violation and the thread that faulted.
void ExpectTheAccessViolationInTheDump(const std::filesystem::path& dump, const std::string& report)
{
    const DumpFault fault = ReadDumpFault(dump);
    ASSERT_TRUE(fault.Found) << "the dump has no exception stream\n" << report;
    EXPECT_EQ(fault.Code, static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;
    EXPECT_NE(fault.Thread, 0u) << report;
}

// Runs the dump writer's start step for `share`, a share in this process, as the report of this process does at start.
GameEngine::ShellProcessResult RunTheWriterStartStepFor(FaultShare& share)
{
    GameEngine::ProcessLaunch launch;
    launch.Executable = GameEngine::PathToUtf8(GameEngine::Platform::GetExecutablePath().parent_path() /
                                               GameEngine::TestUtils::kFaultDumpWriterFile);
    launch.Arguments = {"detach", std::to_string(::GetCurrentProcessId()),
                        std::to_string(reinterpret_cast<std::uintptr_t>(&share))};
    const auto deadline = std::chrono::steady_clock::now() + kProbeTimeout;
    GameEngine::CancellableShellProcess process;
    return process.Run(launch, [deadline] { return std::chrono::steady_clock::now() > deadline; },
                       [](const std::string&) {});
}

// The environment of a probe whose temp folder is `tempFolder` and that has no dump folder variable.
std::vector<GameEngine::Platform::EnvironmentEdit> TempFolderWithoutDumpFolder(const std::filesystem::path& tempFolder)
{
    const std::string temp = GameEngine::PathToUtf8(tempFolder);
    return {{"GE_TEST_CRASH_DUMP_DIR", std::nullopt}, {"TMP", temp}, {"TEMP", temp}};
}
} // namespace

TEST(TestProcessFaultReport, AFaultOnAThreadTheFrameworkDoesNotGuardWritesTheStackAndADump)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportDumps"));

    const ProbeRun run = RunFaultReportProbe(dumps.Path(), kFaultOnAThread);

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    // The fault ended the process: a fault that the framework caught would end it with 1 and a failed test.
    EXPECT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION));
    for (const std::string& line : run.StdoutLines)
        EXPECT_EQ(line.find("SEH exception"), std::string::npos) << line;

    const std::string& report = run.Result.stderrTail;
    EXPECT_NE(report.find("[CRASH] Unhandled access violation"), std::string::npos) << report;
    EXPECT_NE(report.find("FaultReportProbe.exe+0x"), std::string::npos) << report;
    EXPECT_NE(report.find(kProbeFaultingFunction), std::string::npos) << report;

    const std::vector<std::filesystem::path> files = DumpFiles(dumps.Path());
    ASSERT_EQ(files.size(), 1u) << report;
    EXPECT_GT(std::filesystem::file_size(files.front()), 0u);
    EXPECT_NE(report.find("[CRASH] Dump written: "), std::string::npos) << report;

    // The order: the frames without names, the dump, then the frames with names.
    const std::size_t named = report.find("[CRASH] Frames with symbol names:");
    ASSERT_NE(named, std::string::npos) << report;
    EXPECT_LT(report.find("[CRASH] Frames:"), report.find("[CRASH] Dump written: ")) << report;
    EXPECT_LT(report.find("[CRASH] Dump written: "), named) << report;
}

TEST(TestProcessFaultReport, TheReportHandsTheFaultToTheFilterThatWasThereBefore)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportChain"));

    const ProbeRun run = RunFaultReportProbe(dumps.Path(), kFaultOnAThread);

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    const std::size_t end = report.find("[CRASH] End of the fault report");
    ASSERT_NE(end, std::string::npos) << report;
    EXPECT_NE(report.find("[PROBE] The previous filter got the fault", end), std::string::npos) << report;
}

// Without the dump folder variable and an XML record, the dump goes beside the executable, never to the temp folder:
// for a run that is started by hand, that is the user's own.
TEST(TestProcessFaultReport, ADumpWithoutTheFolderVariableOrAnXmlRecordGoesBesideTheExecutable)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("FaultReportTemp"));

    const ProbeRun run =
        RunProbe({"--gtest_filter=" + std::string(kFaultOnAThread)}, TempFolderWithoutDumpFolder(temp.Path()));

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    ASSERT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;
    const std::filesystem::path dump = WrittenDump(report);
    ASSERT_FALSE(dump.empty()) << report;
    std::error_code error;
    const bool besideExecutable =
        std::filesystem::equivalent(dump.parent_path(), ProbeExecutable().parent_path(), error);
    // Outside the test's own folders: the test removes it.
    if (besideExecutable)
        std::filesystem::remove(dump, error);
    EXPECT_TRUE(besideExecutable) << report;
    EXPECT_TRUE(DumpFiles(temp.Path()).empty()) << report;
}

// A relative XML record path names a folder in the folder that the run starts in: the dump goes there.
TEST(TestProcessFaultReport, ADumpWithARelativeXmlRecordGoesBesideTheRecord)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("FaultReportTempOfRelativeRecord"));
    const ScopedTempDir start(MakeUniqueTempDirectory("FaultReportRelativeRecord"));

    const ProbeRun run = RunProbe(
        {"--gtest_filter=" + std::string(kFaultOnAThread), "--gtest_output=xml:" + std::string(kProbeXml)},
        TempFolderWithoutDumpFolder(temp.Path()), start.Path());

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    ASSERT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;
    const std::vector<std::filesystem::path> files = DumpFiles(start.Path());
    ASSERT_EQ(files.size(), 1u) << report;
    EXPECT_GT(std::filesystem::file_size(files.front()), 0u);
    EXPECT_TRUE(DumpFiles(temp.Path()).empty()) << report;
}

// The filter runs on the faulting thread with what is left of its stack, too little for a dump: the report writes its
// frames and no dump, reaches its end, hands the fault on, and the process ends with the code of the fault.
TEST(TestProcessFaultReport, AStackThatIsUsedUpWritesTheFramesAndNoDump)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportStack"));

    const ProbeRun run = RunFaultReportProbe(dumps.Path(), kStackUsedUp);

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    EXPECT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_STACK_OVERFLOW)) << report;
    EXPECT_NE(report.find("[CRASH] Unhandled stack overflow"), std::string::npos) << report;
    EXPECT_NE(report.find("[CRASH]   #0 FaultReportProbe.exe+0x"), std::string::npos) << report;
    EXPECT_TRUE(DumpFiles(dumps.Path()).empty()) << report;
    const std::size_t end = report.find("[CRASH] End of the fault report");
    ASSERT_NE(end, std::string::npos) << report;
    EXPECT_NE(report.find("[PROBE] The previous filter got the fault", end), std::string::npos) << report;
}

// A thread that outlives its test faults while a later test runs: the report names the test that ran at the fault, and
// that test is the last to start, because the report stops every other thread before it writes the dump.
TEST(TestProcessFaultReport, AFaultOnAnotherThreadNamesTheTestThatRanAndNoLaterTestStarts)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportOnward"));

    const ProbeRun run = RunFaultInALaterTest(dumps.Path(), dumps.Path() / "probe.xml");

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    EXPECT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;
    EXPECT_EQ(LastTestThatStarted(run.StdoutLines), kTestAtTheFault) << report;
    EXPECT_NE(report.find("[CRASH] The test at the fault: " + std::string(kTestAtTheFault)), std::string::npos)
        << report;
    EXPECT_NE(report.find("not the test's thread"), std::string::npos) << report;
}

// A thread that faults in a later test, as a driver's thread does, names the test that ran when the thread started.
TEST(TestProcessFaultReport, AFaultOnAnotherThreadNamesTheTestThatStartedTheThread)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportBirth"));

    const ProbeRun run = RunFaultInALaterTest(dumps.Path(), dumps.Path() / "probe.xml");

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    EXPECT_NE(report.find(", during " + std::string(kTestThatStartsTheThread) + "\n"), std::string::npos) << report;
    EXPECT_NE(report.find("[CRASH] The thread started "), std::string::npos) << report;
}

// The cycles that a driver's thread used before its fault tell a thread that faulted in its first steps from one that
// ran for a while.
TEST(TestProcessFaultReport, AFaultOnAnotherThreadStatesTheCyclesThatTheThreadUsed)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportCycles"));

    const ProbeRun run = RunFaultInALaterTest(dumps.Path(), dumps.Path() / kProbeXml);

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    const std::size_t line = report.find(kCyclesLine);
    ASSERT_NE(line, std::string::npos) << report;
    EXPECT_GT(std::strtoull(report.c_str() + line + std::char_traits<char>::length(kCyclesLine), nullptr, 10), 0ull)
        << report;
}

// Without the dump folder variable, a run with an XML record keeps its dump beside the record, not in the temp folder.
TEST(TestProcessFaultReport, ADumpWithoutTheFolderVariableGoesBesideTheXmlRecord)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("FaultReportTempOfRecord"));
    const ScopedTempDir records(MakeUniqueTempDirectory("FaultReportRecords"));

    const ProbeRun run = RunProbe({"--gtest_filter=" + std::string(kFaultOnAThread),
                                   "--gtest_output=xml:" + GameEngine::PathToUtf8(records.Path() / kProbeXml)},
                                  TempFolderWithoutDumpFolder(temp.Path()));

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    ASSERT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;
    const std::vector<std::filesystem::path> files = DumpFiles(records.Path());
    ASSERT_EQ(files.size(), 1u) << report;
    EXPECT_GT(std::filesystem::file_size(files.front()), 0u);
    EXPECT_TRUE(DumpFiles(temp.Path()).empty()) << report;
}

// The test framework cannot finish its XML record after a fault, so the report writes one line beside it: the test at
// the fault, the count of tests that ended before it, and the dump.
TEST(TestProcessFaultReport, AFaultWritesOneLineBesideTheXmlRecord)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportMarker"));
    const std::filesystem::path xml = dumps.Path() / "probe.xml";

    const ProbeRun run = RunFaultInALaterTest(dumps.Path(), xml);

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    const std::filesystem::path marker = std::filesystem::path(xml) += ".crash.txt";
    ASSERT_TRUE(std::filesystem::exists(marker)) << report;
    const std::string line = ReadWholeFile(marker);
    EXPECT_EQ(line.rfind("test " + std::string(kTestAtTheFault) + ";", 0), 0u) << line;
    EXPECT_NE(line.find("; 1 test ended before it, 0 failed;"), std::string::npos) << line;
    const std::vector<std::filesystem::path> files = DumpFiles(dumps.Path());
    ASSERT_EQ(files.size(), 1u) << report;
    EXPECT_NE(line.find("; dump "), std::string::npos) << line;
    EXPECT_NE(line.find(GameEngine::PathToUtf8(files.front().filename())), std::string::npos) << line;
    EXPECT_EQ(line.find('\n'), line.size() - 1) << line;
}

// The report reads the fault's time before it stops the other threads, so a test that starts between the fault and
// the stop is not the test at the fault.
TEST(TestProcessFaultReport, ATestThatStartsBeforeTheStopIsNotTheTestAtTheFault)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportLateStop"));

    const ProbeRun run = RunProbe(
        {"--gtest_filter=" + std::string(kFaultInALaterTest),
         "--gtest_output=xml:" + GameEngine::PathToUtf8(dumps.Path() / kProbeXml)},
        {{"GE_TEST_CRASH_DUMP_DIR", GameEngine::PathToUtf8(dumps.Path())},
         {"GE_TEST_FAULT_REPORT_STOP_DELAY_MS", std::to_string(kStopDelayPastTheNextTest.count())}});

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    EXPECT_NE(report.find("[CRASH] The test at the fault: " + std::string(kTestAtTheFault) + ","), std::string::npos)
        << report;
    EXPECT_NE(report.find("[CRASH] Tests that started after the fault, before the report stopped the threads: 1,"),
              std::string::npos)
        << report;
}

// A stopped thread that holds the heap lock blocks the system's path conversion: the line beside the XML record is on
// disk all the same.
TEST(TestProcessFaultReport, AStoppedThreadThatHoldsTheHeapLockLeavesTheLineBesideTheXmlRecord)
{
    const ScopedTempDir folder(MakeUniqueTempDirectory("FaultReportHeapLock"));

    const ProbeRun run = RunFaultWhileALockIsHeld(folder.Path(), kHeapLockHeld);

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string line = ReadWholeFile((folder.Path() / kProbeXml) += kMarkerSuffix);
    EXPECT_EQ(line.rfind("test " + std::string(kHeapLockHeld) + ";", 0), 0u) << run.Result.stderrTail;
}

// A stopped thread holds the heap lock of a heap that has run for a while, as the main thread of a suite did inside a
// free: the report reaches the dump before it waits for the lock. The dump, written from another process, needs no lock
// of the probe, and the probe ends with the code of the fault.
TEST(TestProcessFaultReport, AStoppedThreadThatHoldsTheHeapLockDoesNotBlockTheDump)
{
    const ScopedTempDir folder(MakeUniqueTempDirectory("FaultReportWarmHeapLock"));

    const ProbeRun run = RunFaultWithADumpWhileALockIsHeld(folder.Path(), kHeapLockOfAWarmHeapHeld);

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    EXPECT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;
    const std::filesystem::path dump = WrittenDump(report);
    ASSERT_FALSE(dump.empty()) << report;
    ExpectTheAccessViolationInTheDump(dump, report);
}

// The dump writer that the report of this process started is no child of this process: tests that count the child
// processes of their process see only what they start.
TEST(TestProcessFaultReport, TheDumpWriterOfThisProcessRunsAndIsNoChildOfIt)
{
    const DWORD self = ::GetCurrentProcessId();
    const DWORD writer = GameEngine::TestUtils::FaultDumpWriterProcessId();
    ASSERT_NE(writer, 0u);
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    ASSERT_NE(snapshot, INVALID_HANDLE_VALUE);
    int children = 0;
    std::optional<PROCESSENTRY32W> writerEntry;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = ::Process32FirstW(snapshot, &entry); more; more = ::Process32NextW(snapshot, &entry))
    {
        if (entry.th32ParentProcessID == self)
            ++children;
        if (entry.th32ProcessID == writer)
            writerEntry = entry;
    }
    ::CloseHandle(snapshot);
    EXPECT_EQ(children, 0);
    ASSERT_TRUE(writerEntry.has_value());
    EXPECT_EQ(std::wstring_view(writerEntry->szExeFile), GameEngine::TestUtils::kFaultDumpWriterFile);
    EXPECT_NE(writerEntry->th32ParentProcessID, self);
}

// A writer of another build would read the share at other offsets: the start step refuses a share of another size and
// starts no writer.
TEST(TestProcessFaultReport, TheDumpWriterRefusesAShareOfAnotherBuild)
{
    FaultShare share;
    share.Size = sizeof(FaultShare) + sizeof(std::uint64_t);

    const GameEngine::ShellProcessResult result = RunTheWriterStartStepFor(share);

    ASSERT_FALSE(result.cancelled) << "the start step did not end within the timeout";
    EXPECT_EQ(static_cast<std::uint32_t>(result.exitCode), GameEngine::TestUtils::kFaultDumpWriterExitOtherBuild);
    EXPECT_EQ(share.WriterProcess, 0u);
}

// A stopped thread that holds the loader lock blocks every thread that starts and every module load in the probe: the
// dump writer, started at program start, reads the probe from outside, and the probe ends with the code of the fault.
TEST(TestProcessFaultReport, AStoppedThreadThatHoldsTheLoaderLockDoesNotBlockTheDump)
{
    const ScopedTempDir folder(MakeUniqueTempDirectory("FaultReportLoaderLock"));

    const ProbeRun run = RunFaultWithADumpWhileALockIsHeld(folder.Path(), kLoaderLockHeld);

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    EXPECT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;
    const std::filesystem::path dump = WrittenDump(report);
    ASSERT_FALSE(dump.empty()) << report;
    ExpectTheAccessViolationInTheDump(dump, report);
}

// A report that runs past its time limit, here because the stop of the other threads comes later than the limit: the
// watchdog, parked since program start, ends the process at the limit with the code of the fault.
TEST(TestProcessFaultReport, AReportThatRunsPastItsTimeLimitEndsTheProcessWithTheCodeOfTheFault)
{
    const ScopedTempDir dumps(MakeUniqueTempDirectory("FaultReportTimeLimit"));

    const ProbeRun run = RunProbe(
        {"--gtest_filter=" + std::string(kFaultOnAThread)},
        {{"GE_TEST_CRASH_DUMP_DIR", GameEngine::PathToUtf8(dumps.Path())},
         {"GE_TEST_FAULT_REPORT_TIME_LIMIT_MS", std::to_string(kReportTimeLimitInTests.count())},
         {"GE_TEST_FAULT_REPORT_STOP_DELAY_MS", std::to_string(kStopDelayPastTheTimeLimit.count())}});

    ASSERT_FALSE(run.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = run.Result.stderrTail;
    EXPECT_EQ(static_cast<DWORD>(run.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;
    EXPECT_NE(report.find(kReportTimeLimitLine), std::string::npos) << report;
}

// The test-only time limit can only shorten the report's limit: 0 would end the process before the line reaches the
// disk, and a longer or saturated value would lengthen the limit or remove it.
TEST(TestProcessFaultReportTimeLimit, ZeroKeepsTheDefault)
{
    EXPECT_EQ(GameEngine::TestUtils::FaultReportTimeLimitFor(L"0"), kReportTimeLimitDefault);
}

TEST(TestProcessFaultReportTimeLimit, OneMillisecondIsTaken)
{
    EXPECT_EQ(GameEngine::TestUtils::FaultReportTimeLimitFor(L"1"), std::chrono::milliseconds(1));
}

TEST(TestProcessFaultReportTimeLimit, TheDefaultIsTaken)
{
    EXPECT_EQ(GameEngine::TestUtils::FaultReportTimeLimitFor(L"180000"), kReportTimeLimitDefault);
}

TEST(TestProcessFaultReportTimeLimit, AValueAboveTheDefaultKeepsTheDefault)
{
    EXPECT_EQ(GameEngine::TestUtils::FaultReportTimeLimitFor(L"180001"), kReportTimeLimitDefault);
}

TEST(TestProcessFaultReportTimeLimit, TheValueThatSleepReadsAsInfiniteKeepsTheDefault)
{
    EXPECT_EQ(GameEngine::TestUtils::FaultReportTimeLimitFor(L"4294967295"), kReportTimeLimitDefault);
}

TEST(TestProcessFaultReportTimeLimit, TextThatIsNotANumberKeepsTheDefault)
{
    EXPECT_EQ(GameEngine::TestUtils::FaultReportTimeLimitFor(L"2s"), kReportTimeLimitDefault);
}
