// The fault report that every Windows test process carries (TestProcessFaultReport_Win32.cpp). The tests start
// FaultReportProbe, a test executable staged beside this one whose one test faults on a thread that the test framework
// does not guard.
#include "Engine/Build/CancellableShellProcess.h"
#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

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

// Runs FaultReportProbe with the one argument `argument` and the environment edits `environment`.
ProbeRun RunProbe(const std::string& argument, std::vector<GameEngine::Platform::EnvironmentEdit> environment)
{
    GameEngine::ProcessLaunch launch;
    launch.Executable =
        GameEngine::PathToUtf8(GameEngine::Platform::GetExecutablePath().parent_path() / "FaultReportProbe.exe");
    launch.Arguments.push_back(argument);
    launch.Environment = std::move(environment);

    const auto deadline = std::chrono::steady_clock::now() + kProbeTimeout;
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
    return RunProbe("--gtest_filter=" + probeTest, {{"GE_TEST_CRASH_DUMP_DIR", GameEngine::PathToUtf8(dumpFolder)}});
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

// Without the dump folder variable, the dump goes to the folder that holds the process's temp root: a faulting process
// leaves its root, and the start of the next test program in that temp folder removes the root.
TEST(TestProcessFaultReport, ADumpWithoutTheFolderVariableStaysWhenTheNextTestProgramStarts)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("FaultReportTemp"));

    const ProbeRun faulted = RunProbe("--gtest_filter=" + std::string(kFaultOnAThread),
                                      TempFolderWithoutDumpFolder(temp.Path()));
    ASSERT_FALSE(faulted.Result.cancelled) << "the probe did not end within the timeout";
    const std::string& report = faulted.Result.stderrTail;
    ASSERT_EQ(static_cast<DWORD>(faulted.Result.exitCode), static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION)) << report;

    const ProbeRun next = RunProbe("--gtest_list_tests", TempFolderWithoutDumpFolder(temp.Path()));
    ASSERT_FALSE(next.Result.cancelled) << "the probe did not end within the timeout";
    ASSERT_EQ(next.Result.exitCode, 0) << next.Result.stderrTail;

    const std::vector<std::filesystem::path> files = DumpFiles(temp.Path());
    ASSERT_EQ(files.size(), 1u) << report;
    EXPECT_GT(std::filesystem::file_size(files.front()), 0u);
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
