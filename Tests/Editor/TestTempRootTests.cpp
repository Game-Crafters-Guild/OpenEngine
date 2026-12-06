// The temp root of a test program (Tests/TestTempRoot.cpp). The tests start ProcessStreamProbe, a test executable
// that holds the temp root too: with another temp folder it makes a root of its own and removes it, and with the
// test's temp folder it keeps the test's root.
#include "Engine/Build/CancellableShellProcess.h"

#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using GameEngine::CancellableShellProcess;
using GameEngine::ProcessLaunch;
using GameEngine::ShellProcessResult;
using GameEngine::Platform::EnvironmentEdit;
using GameEngine::TestUtils::GetProcessIdForTests;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ProcessIdOfTempRoot;
using GameEngine::TestUtils::ScopedTempDir;
using GameEngine::TestUtils::TempRootName;

#if defined(_WIN32)
constexpr const char* kProbeName = "ProcessStreamProbe.exe";
// The first variable of GetTempPath; the temp root also sets TEMP.
constexpr const char* kTempVariable = "TMP";
#else
constexpr const char* kProbeName = "ProcessStreamProbe";
constexpr const char* kTempVariable = "TMPDIR";
#endif

// How long a test waits for the probe to start or to end.
constexpr std::chrono::seconds kProbeTimeout{30};
// How often a test reads whether the probe has started.
constexpr std::chrono::milliseconds kProbePollInterval{10};

// The temp folder, read by a static initializer of this file. The linker puts this file after the temp root's file.
fs::path ReadTempFolderAtStartup()
{
    std::error_code error;
    return fs::temp_directory_path(error);
}

const fs::path kTempFolderAtStartup = ReadTempFolderAtStartup();

// The folder of a temp path that can end in a separator.
fs::path FolderOf(const fs::path& temp)
{
    return temp.has_filename() ? temp : temp.parent_path();
}

fs::path ProbePath()
{
    return GameEngine::Platform::GetExecutablePath().parent_path() / kProbeName;
}

// The edits that give a child `folder` as its temp folder, in the form the system gives (a trailing separator).
std::vector<EnvironmentEdit> TempFolderEdits(const fs::path& folder)
{
    const std::string value = GameEngine::PathToUtf8(folder / fs::path());
#if defined(_WIN32)
    return {{"TMP", value}, {"TEMP", value}};
#else
    return {{"TMPDIR", value}};
#endif
}

ProcessLaunch ProbeLaunch(std::vector<std::string> arguments, std::vector<EnvironmentEdit> environment)
{
    ProcessLaunch launch;
    launch.Executable = GameEngine::PathToUtf8(ProbePath());
    launch.Arguments = std::move(arguments);
    launch.Environment = std::move(environment);
    return launch;
}

// Runs the probe to its end and returns the temp folder that it reports, or nullopt when it reports none.
std::optional<fs::path> ReportedTempFolder(std::vector<EnvironmentEdit> environment)
{
    const std::string prefix = std::string("[") + kTempVariable + "=";
    std::optional<fs::path> reported;
    CancellableShellProcess probe;
    const ShellProcessResult result = probe.Run(
        ProbeLaunch({"report", kTempVariable}, std::move(environment)), [] { return false; },
        [&prefix, &reported](const std::string& line)
        {
            if (line.starts_with(prefix) && line.ends_with("]"))
                reported = GameEngine::PathFromUtf8(line.substr(prefix.size(), line.size() - prefix.size() - 1));
        });
    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    return reported;
}

// The temp roots in `folder`.
std::vector<fs::path> RootsIn(const fs::path& folder)
{
    std::vector<fs::path> roots;
    std::error_code error;
    for (fs::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error))
    {
        if (ProcessIdOfTempRoot(GameEngine::PathToUtf8(entry->path().filename())))
            roots.push_back(entry->path());
    }
    return roots;
}

bool IsEmptyFolder(const fs::path& folder)
{
    std::error_code error;
    return fs::is_empty(folder, error) && !error;
}

// A probe that sleeps, with `folder` as its temp folder, in a job until Kill() ends it as a crash would: the probe
// runs no exit code.
class SleepingProbe
{
  public:
    explicit SleepingProbe(const fs::path& folder)
    {
        m_Jobs.Run([this, folder] { Run(folder); }, m_Done);
    }

    ~SleepingProbe() { Kill(); }

    SleepingProbe(const SleepingProbe&) = delete;
    SleepingProbe& operator=(const SleepingProbe&) = delete;

    // True when the probe has started its sleep, so its static initializers have run.
    bool WaitUntilSleeping() const
    {
        const auto deadline = std::chrono::steady_clock::now() + kProbeTimeout;
        while (!m_Sleeping && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(kProbePollInterval);
        return m_Sleeping;
    }

    void Kill()
    {
        m_Kill = true;
        m_Jobs.Wait(m_Done);
    }

  private:
    void Run(const fs::path& folder)
    {
        CancellableShellProcess probe;
        probe.Run(ProbeLaunch({"sleep"}, TempFolderEdits(folder)), [this] { return m_Kill.load(); },
                  [this](const std::string& line) { m_Sleeping = m_Sleeping || line == "sleeping"; });
    }

    std::atomic<bool> m_Sleeping = false;
    std::atomic<bool> m_Kill = false;
    // One worker: the job holds it for the life of the probe.
    JobSystem::WorkStealingThreadPool m_Jobs{1};
    JobSystem::JobCounter m_Done;
};
} // namespace

TEST(TestTempRoot, TheProgramsTempFolderIsAFolderOfItsOwnNamedForItsProcess)
{
    const fs::path folder = FolderOf(fs::temp_directory_path());

    EXPECT_EQ(GameEngine::PathToUtf8(folder.filename()), TempRootName(GetProcessIdForTests()));
    EXPECT_TRUE(fs::is_directory(folder));
}

TEST(TestTempRoot, AStaticInitializerOfATestFileReadsTheRoot)
{
    EXPECT_EQ(GameEngine::PathToUtf8(FolderOf(kTempFolderAtStartup).filename()), TempRootName(GetProcessIdForTests()))
        << "read at startup: " << GameEngine::PathToUtf8(kTempFolderAtStartup);
}

TEST(TestTempRoot, AProgramStartedWithAnotherTempFolderMakesARootThereAndRemovesItAtItsExit)
{
    const ScopedTempDir base(MakeUniqueTempDirectory("ge_temp_root_exit"));

    const std::optional<fs::path> reported = ReportedTempFolder(TempFolderEdits(base.Path()));

    ASSERT_TRUE(reported.has_value());
    const fs::path root = FolderOf(*reported);
    EXPECT_EQ(root.parent_path(), base.Path());
    EXPECT_TRUE(ProcessIdOfTempRoot(GameEngine::PathToUtf8(root.filename())).has_value())
        << "the probe's temp folder: " << GameEngine::PathToUtf8(*reported);
    EXPECT_TRUE(IsEmptyFolder(base.Path())) << "the probe left its root";
}

TEST(TestTempRoot, AProgramStartedWithTheTestsTempFolderKeepsTheTestsRootAndLeavesIt)
{
    const fs::path ownRoot = FolderOf(fs::temp_directory_path());
    ASSERT_EQ(GameEngine::PathToUtf8(ownRoot.filename()), TempRootName(GetProcessIdForTests()));

    const std::optional<fs::path> reported = ReportedTempFolder({});

    ASSERT_TRUE(reported.has_value());
    EXPECT_EQ(FolderOf(*reported), ownRoot);
    EXPECT_TRUE(fs::is_directory(ownRoot)) << "the probe removed the test's root";
}

// A forked child, as of a death test of the "fast" style, has a copy of the root and runs its destructor when it ends
// through std::exit. Only the process that made the root removes it.
TEST(TestTempRoot, AForkedChildThatExitsKeepsTheRootOfItsParent)
{
#if defined(_WIN32)
    GTEST_SKIP() << "Windows has no fork: a death test starts the program again, and that process keeps the root";
#else
    const ScopedTempDir base(MakeUniqueTempDirectory("ge_temp_root_fork"));
    std::vector<std::string> lines;
    CancellableShellProcess probe;
    const ShellProcessResult result =
        probe.Run(ProbeLaunch({"fork-exit"}, TempFolderEdits(base.Path())), [] { return false; },
                  [&lines](const std::string& line) { lines.push_back(line); });

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_NE(std::find(lines.begin(), lines.end(), "temp-folder-kept=1"), lines.end())
        << "the forked child removed the probe's root: " << ::testing::PrintToString(lines);
    EXPECT_TRUE(IsEmptyFolder(base.Path())) << "the probe left its root";
#endif
}

// A dotnet build that a test starts leaves no MSBuild process for a later build: that process would keep this
// program's root as its temp folder after the root is gone, and the later build would fail.
TEST(TestTempRoot, AProgramThatATestStartsHasMSBuildNodeReuseOff)
{
    constexpr std::string_view kVariable = "MSBUILDDISABLENODEREUSE";
    std::vector<std::string> lines;
    CancellableShellProcess probe;
    probe.Run(ProbeLaunch({"report", std::string(kVariable)}, {}), [] { return false; },
              [&lines](const std::string& line) { lines.push_back(line); });

    EXPECT_NE(std::find(lines.begin(), lines.end(), "[" + std::string(kVariable) + "=1]"), lines.end())
        << ::testing::PrintToString(lines);
}

TEST(TestTempRoot, AStartKeepsTheRootOfALiveRunAndRemovesTheRootOfAKilledRun)
{
    const ScopedTempDir base(MakeUniqueTempDirectory("ge_temp_root_sweep"));
    SleepingProbe sleeper(base.Path());
    ASSERT_TRUE(sleeper.WaitUntilSleeping()) << "the sleeping probe did not start";
    const std::vector<fs::path> liveRoots = RootsIn(base.Path());
    ASSERT_EQ(liveRoots.size(), 1u) << "the sleeping probe has one root";

    ReportedTempFolder(TempFolderEdits(base.Path()));
    const std::vector<fs::path> rootsAfterASiblingRan = RootsIn(base.Path());
    sleeper.Kill();
    const std::vector<fs::path> rootsAfterTheKill = RootsIn(base.Path());
    ReportedTempFolder(TempFolderEdits(base.Path()));

    EXPECT_EQ(rootsAfterASiblingRan, liveRoots) << "a start keeps the root of a live run";
    EXPECT_EQ(rootsAfterTheKill, liveRoots) << "a killed run leaves its root";
    EXPECT_TRUE(IsEmptyFolder(base.Path())) << "a start removes the root of a killed run";
}

TEST(TestTempRoot, EveryGoogleTestProgramOfTheBuildHoldsTheTempRoot)
{
    // The build writes the list (ge_write_googletest_programs, cmake/BuildsystemTargets.cmake): each executable with
    // GoogleTest in its link closure, and 1 when Tests/TestTempRoot.cpp compiles into it.
    const fs::path list = GameEngine::Platform::GetExecutablePath().parent_path() / "GoogleTestPrograms.txt";
    std::ifstream file(list);
    ASSERT_TRUE(file.is_open()) << GameEngine::PathToUtf8(list)
                                << " is missing: the build writes it when CMake generates the build files";

    std::vector<std::string> programs;
    std::vector<std::string> withoutTheRoot;
    std::string line;
    while (std::getline(file, line))
    {
        // "<program> 1" when the program holds the root, else "<program> 0".
        const std::vector<std::string_view> fields = GameEngine::Split(line, ' ');
        if (fields.empty())
            continue;
        programs.emplace_back(fields.front());
        if (fields.size() != 2 || fields.back() != "1")
            withoutTheRoot.emplace_back(fields.front());
    }

    EXPECT_NE(std::find(programs.begin(), programs.end(), "EditorTests"), programs.end())
        << "the list does not name this program";
    EXPECT_TRUE(withoutTheRoot.empty()) << "GoogleTest programs without Tests/TestTempRoot.cpp: "
                                        << ::testing::PrintToString(withoutTheRoot)
                                        << ". Mark each with ge_set_output_tests.";
}
