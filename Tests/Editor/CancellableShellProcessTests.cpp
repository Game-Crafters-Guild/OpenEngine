// Runtime tests for CancellableShellProcess: output capture, exit-code reporting,
// per-line streaming, and cooperative cancellation. Uses only universal shell
// builtins (echo / exit) plus a long no-op command that the cancellation test
// terminates early, so the suite never hangs.
//
// RunProcessCapturedTests covers the sibling free function, whose contract is the
// opposite one: no shell parses the arguments, so each one must arrive in the
// child's argv exactly as it was passed. The ArgvEcho fixture reports what
// arrived.
//
// The argv Run() tests drive ProcessStreamProbe, which writes known shapes to
// stdout and stderr and reports its stdin, working directory and environment.

#include "Engine/Build/CancellableShellProcess.h"
#include "EngineLogCapture.h"
#include "OpenDescriptors.h"

#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include "../ScopedCurrentPath.h"
#include "../TestEnvVar.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <ctime>
#  include <signal.h>
#  include <stdexcept>
#  include <unistd.h>
#endif

using GameEngine::CancellableShellProcess;
using GameEngine::kMaxProcessStdoutLineBytes;
using GameEngine::kProcessStderrTailBytes;
#if !defined(_WIN32)
using GameEngine::PathWithPackageManagerFolders;
#endif
using GameEngine::ProcessLaunch;
using GameEngine::RunProcessCaptured;
using GameEngine::ShellProcessResult;

namespace GameEngine {
// Reads how many threads a runner started.
struct CancellableShellProcessTestAccess
{
    static std::size_t ThreadStarts(const CancellableShellProcess& process) { return process.m_ThreadStarts; }
};
} // namespace GameEngine

namespace {
#if defined(_WIN32)
const char* kEchoCommand  = "echo CSP_marker_12345";
const char* kExit3Command = "exit 3";
const char* kLongCommand  = "powershell -NoProfile -Command Start-Sleep -Seconds 30";  // 30s if never cancelled
const char* kArgvEchoName = "ArgvEcho.exe";
const char* kProbeName    = "ProcessStreamProbe.exe";
#else
const char* kEchoCommand  = "echo CSP_marker_12345";
const char* kExit3Command = "exit 3";
const char* kLongCommand  = "sleep 30";
const char* kArgvEchoName = "ArgvEcho";
const char* kProbeName    = "ProcessStreamProbe";
#endif

// A hung child would otherwise stall the suite; ArgvEcho prints and exits.
constexpr std::chrono::seconds kArgvEchoTimeout{30};

auto NeverCancel = [] { return false; };

// Anchored to this executable, never to the working directory: the fixture is
// staged beside the test binary.
std::filesystem::path ArgvEchoPath()
{
    const std::filesystem::path self = GameEngine::Platform::GetExecutablePath();
    if (self.empty())
        return {};
    return self.parent_path() / kArgvEchoName;
}

std::filesystem::path ProbePath()
{
    return GameEngine::Platform::GetExecutablePath().parent_path() / kProbeName;
}

ProcessLaunch ProbeLaunch(std::vector<std::string> arguments)
{
    ProcessLaunch launch;
    launch.Executable = ProbePath().string();
    launch.Arguments = std::move(arguments);
    return launch;
}

// Runs the argv overload, collecting the lines handed to the callback.
ShellProcessResult RunCollecting(const ProcessLaunch& launch, std::vector<std::string>& lines)
{
    CancellableShellProcess proc;
    return proc.Run(launch, NeverCancel, [&lines](const std::string& line) { lines.push_back(line); });
}

// The watchdog of RunCollectingKilledAfter30Seconds: kills the run of `proc` unless `finished` is set within 30 s.
void KillUnlessFinishedWithin30Seconds(CancellableShellProcess& proc, const std::atomic<bool>& finished)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (!finished.load())
        proc.Kill();
}

// As RunCollecting, but a run that is still going after 30 s is killed: a deadlocked run then
// ends cancelled and fails its test instead of stalling the suite.
ShellProcessResult RunCollectingKilledAfter30Seconds(const ProcessLaunch& launch, std::vector<std::string>& lines)
{
    CancellableShellProcess proc;
    std::atomic<bool> finished{false};
    std::thread watchdog(KillUnlessFinishedWithin30Seconds, std::ref(proc), std::cref(finished));
    const ShellProcessResult result =
        proc.Run(launch, NeverCancel, [&lines](const std::string& line) { lines.push_back(line); });
    finished.store(true);
    watchdog.join();
    return result;
}

// Sets a variable in this process for one test and restores the previous state after.
class ScopedParentVariable
{
public:
    ScopedParentVariable(const char* name, const char* value) : m_Name(name)
    {
        if (const char* previous = std::getenv(name))
            m_Previous = previous;
        Set(value);
    }
    ~ScopedParentVariable() { Set(m_Previous ? m_Previous->c_str() : nullptr); }

    ScopedParentVariable(const ScopedParentVariable&) = delete;
    ScopedParentVariable& operator=(const ScopedParentVariable&) = delete;

private:
    void Set(const char* value)
    {
#if defined(_WIN32)
        _putenv_s(m_Name.c_str(), value ? value : "");
#else
        if (value)
            setenv(m_Name.c_str(), value, 1);
        else
            unsetenv(m_Name.c_str());
#endif
    }

    std::string m_Name;
    std::optional<std::string> m_Previous;
};

#if !defined(_WIN32)
// Writes `text` to `file` and sets the owner's read, write and execute bits.
void WriteExecutableFile(const std::filesystem::path& file, std::string_view text)
{
    std::ofstream(file, std::ios::binary) << text;
    std::filesystem::permissions(file, std::filesystem::perms::owner_all);
}

// Two files with the execute bit that the system does not start: text without a "#!" line and an
// empty file. A shell that ran the text would write the marker with a builtin, so PATH needs no folder.
class FilesThatAreNotPrograms
{
public:
    static constexpr const char* kTextName = "ge-csp-text-without-interpreter";

    explicit FilesThatAreNotPrograms(const std::filesystem::path& folder)
        : m_Folder(folder), m_Marker(folder / "a shell ran the text")
    {
        WriteExecutableFile(m_Folder / kTextName, "echo ran > '" + m_Marker.string() + "'\n");
        WriteExecutableFile(m_Folder / "empty", "");
    }

    // Each file by its path, and the text by its bare name, which PATH finds when it names the folder.
    std::vector<std::string> Executables() const
    {
        return {(m_Folder / kTextName).string(), (m_Folder / "empty").string(), kTextName};
    }

    const std::filesystem::path& Marker() const { return m_Marker; }

private:
    std::filesystem::path m_Folder;
    std::filesystem::path m_Marker;
};

// A PATH whose first folder holds a file named like ArgvEcho without the execute bit, and whose
// second folder holds ArgvEcho: a search must pass the first file and start the second.
std::string WritePathWithAFileThatCannotRunFirst(const std::filesystem::path& folder)
{
    std::ofstream(folder / kArgvEchoName, std::ios::binary) << "not a program";
    return folder.string() + ":" + ArgvEchoPath().parent_path().string();
}

// A script that prints each argument in brackets on a line of its own, started by its "#!" line.
constexpr std::string_view kEchoArgumentsScript = "#!/bin/sh\nprintf '[%s]\\n' \"$@\"\n";

// The descendant that the probe's "stdin-holder" mode names on stdout. It is not a child of
// this process: the destructor ends it by its process id while it still lives.
class ProbeDescendant
{
public:
    ProbeDescendant() = default;
    ~ProbeDescendant()
    {
        if (IsOpen() && IsAlive())
            ::kill(m_ProcessId, SIGKILL);
    }

    ProbeDescendant(const ProbeDescendant&) = delete;
    ProbeDescendant& operator=(const ProbeDescendant&) = delete;

    // Takes the process id that a "descendant=<process id>" line names. Other lines are ignored.
    void OpenFromLine(const std::string& line)
    {
        constexpr std::string_view kPrefix = "descendant=";
        if (IsOpen() || !line.starts_with(kPrefix))
            return;
        const std::optional<std::uint64_t> processId =
            GameEngine::ParseUnsigned(std::string_view(line).substr(kPrefix.size()));
        if (processId && *processId > 0)
            m_ProcessId = static_cast<pid_t>(*processId);
    }

    bool IsOpen() const { return m_ProcessId > 0; }
    bool IsAlive() const { return ::kill(m_ProcessId, 0) == 0; }

private:
    pid_t m_ProcessId = -1;
};
#endif

#if defined(_WIN32)
// An inheritable event in this process, named so the probe's "holds" mode can tell
// whether the handle value it was given names this event in the child.
class InheritableMarker
{
public:
    InheritableMarker() : m_Name("GE_CSP_Marker_" + std::to_string(::GetCurrentProcessId()))
    {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        m_Event = ::CreateEventA(&sa, TRUE, FALSE, m_Name.c_str());
    }
    ~InheritableMarker() { ::CloseHandle(m_Event); }

    InheritableMarker(const InheritableMarker&) = delete;
    InheritableMarker& operator=(const InheritableMarker&) = delete;

    bool IsValid() const { return m_Event != nullptr; }
    const std::string& Name() const { return m_Name; }
    std::string HandleValue() const { return std::to_string(reinterpret_cast<std::uintptr_t>(m_Event)); }

private:
    std::string m_Name;
    HANDLE m_Event = nullptr;
};

// The descendant that the probe's "stdin-holder" mode names on stdout. The open
// handle keeps its process id from reuse; the destructor ends the descendant.
class ProbeDescendant
{
public:
    ProbeDescendant() = default;
    ~ProbeDescendant()
    {
        if (m_Process == nullptr)
            return;
        ::TerminateProcess(m_Process, 1);
        ::WaitForSingleObject(m_Process, INFINITE);
        ::CloseHandle(m_Process);
    }

    ProbeDescendant(const ProbeDescendant&) = delete;
    ProbeDescendant& operator=(const ProbeDescendant&) = delete;

    // Opens the process that a "descendant=<process id>" line names, only when its
    // image is the probe. Other lines are ignored.
    void OpenFromLine(const std::string& line)
    {
        constexpr std::string_view kPrefix = "descendant=";
        if (m_Process != nullptr || !line.starts_with(kPrefix))
            return;
        const std::optional<std::uint64_t> processId =
            GameEngine::ParseUnsigned(std::string_view(line).substr(kPrefix.size()));
        if (!processId)
            return;
        HANDLE process = ::OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                       static_cast<DWORD>(*processId));
        if (process == nullptr)
            return;
        wchar_t image[MAX_PATH];
        DWORD imageLength = MAX_PATH;
        std::error_code error;
        if (!::QueryFullProcessImageNameW(process, 0, image, &imageLength) ||
            !std::filesystem::equivalent(std::filesystem::path(image), ProbePath(), error))
        {
            ::CloseHandle(process);
            return;
        }
        m_Process = process;
    }

    bool IsOpen() const { return m_Process != nullptr; }
    bool IsAlive() const { return ::WaitForSingleObject(m_Process, 0) == WAIT_TIMEOUT; }

private:
    HANDLE m_Process = nullptr;
};

// A made-up program name that no installed tool has: the tests copy the probe under it.
constexpr const char* kStandInName = "ge-csp-stand-in-4c7e";

// Copies the probe into `folder` as the stand-in. Its "folder" mode prints the name of `folder`.
void CopyProbeAsStandIn(const std::filesystem::path& folder)
{
    std::filesystem::create_directories(folder);
    std::filesystem::copy_file(ProbePath(), folder / (std::string(kStandInName) + ".exe"));
}

// Lets the system search the current folder for a bare name, as in an Editor that a user starts: some shells set
// NoDefaultCurrentDirectoryInExePath, which makes that search skip the current folder.
const char* const kSkipCurrentFolderVariable = "NoDefaultCurrentDirectoryInExePath";

// What the launch's PATH holds when a copy of the stand-in is in the current folder.
enum class LaunchPath : std::uint8_t
{
    FolderWithACopy,  // an absolute folder that holds a second copy
    CurrentFolder,    // "." only
    Removed,          // the launch removes PATH
};

// Starts `executable` with a copy of the stand-in in the current folder and the launch's PATH as `launchPath` states.
// The Editor's current folder is the root of the open project, so the test makes a current folder of its own.
void RunWithACopyInTheCurrentFolder(const std::string& executable, LaunchPath launchPath, ShellProcessResult& result,
                                    std::vector<std::string>& lines)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv current folder"));
    CopyProbeAsStandIn(directory.Path() / "current");
    CopyProbeAsStandIn(directory.Path() / "on-path");
    const GameEngine::Testing::ScopedEnvVar searchCurrentFolder(kSkipCurrentFolderVariable, "");
    const GameEngine::TestUtils::ScopedCurrentPath current(directory.Path() / "current");
    ASSERT_TRUE(current.IsActive());
    ProcessLaunch launch;
    launch.Executable = executable;
    launch.Arguments = {"folder"};
    if (launchPath == LaunchPath::FolderWithACopy)
        launch.Environment = {{"PATH", GameEngine::PathToUtf8(directory.Path() / "on-path")}};
    else if (launchPath == LaunchPath::CurrentFolder)
        launch.Environment = {{"PATH", "."}};
    else
        launch.Environment = {{"PATH", std::nullopt}};
    result = RunCollecting(launch, lines);
}
#endif
} // namespace

TEST(CancellableShellProcessTests, CapturesOutputAndZeroExit)
{
    CancellableShellProcess proc;
    const ShellProcessResult result = proc.Run(kEchoCommand, {}, NeverCancel, nullptr);
    EXPECT_EQ(result.exitCode, 0);
    EXPECT_FALSE(result.cancelled);
    EXPECT_NE(result.output.find("CSP_marker_12345"), std::string::npos) << result.output;
}

TEST(CancellableShellProcessTests, ReportsNonZeroExitCode)
{
    CancellableShellProcess proc;
    const ShellProcessResult result = proc.Run(kExit3Command, {}, NeverCancel, nullptr);
    EXPECT_EQ(result.exitCode, 3);
    EXPECT_FALSE(result.cancelled);
}

TEST(CancellableShellProcessTests, StreamsOutputLinesToCallback)
{
    CancellableShellProcess proc;
    std::vector<std::string> lines;
    const ShellProcessResult result =
        proc.Run(kEchoCommand, {}, NeverCancel,
                 [&](const std::string& line) { lines.push_back(line); });

    EXPECT_EQ(result.exitCode, 0);
    bool sawMarker = false;
    for (const std::string& line : lines)
        if (line.find("CSP_marker_12345") != std::string::npos)
            sawMarker = true;
    EXPECT_TRUE(sawMarker) << "lines streamed: " << lines.size();
}

TEST(CancellableShellProcessTests, CancellationTerminatesPromptlyWithoutHanging)
{
    CancellableShellProcess proc;
    // Cancel on the first poll: Run() must terminate the long-running child and
    // return quickly (well under the command's 30s), reporting cancellation.
    const ShellProcessResult result = proc.Run(kLongCommand, {}, [] { return true; }, nullptr);

    EXPECT_TRUE(result.cancelled);
    EXPECT_NE(result.exitCode, 0);  // terminated, not a clean exit
}

TEST(RunProcessCapturedTests, ArgumentsReachTheChildVerbatim)
{
    const std::filesystem::path echo = ArgvEchoPath();
    ASSERT_FALSE(echo.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(echo)) << echo.string();

    // Every shape a command line can lose: a space (forces quoting), an empty
    // argument (vanishes unless emitted as ""), an embedded quote, and a
    // trailing backslash (which would otherwise escape the closing quote).
    const std::vector<std::string> arguments = {
        "plain", "two words", "", "say \"hi\"", "C:\\dir name\\", "-D", "HAS_POSITION",
    };
    const ShellProcessResult result =
        RunProcessCaptured(echo.string(), arguments, kArgvEchoTimeout);

    EXPECT_EQ(result.exitCode, 0) << result.output;
    EXPECT_FALSE(result.cancelled);

    std::string expected;
    for (const std::string& argument : arguments)
        expected += "[" + argument + "]\n";

    // The Windows CRT writes stdout in text mode, so the child's \n reaches the
    // pipe as \r\n; the argument text itself carries no carriage returns.
    std::string actual = result.output;
    actual.erase(std::remove(actual.begin(), actual.end(), '\r'), actual.end());
    EXPECT_EQ(actual, expected);
}

#if defined(_WIN32)
TEST(RunProcessCapturedTests, ChildInheritsOnlyItsOutputPipe)
{
    const InheritableMarker marker;
    ASSERT_TRUE(marker.IsValid());

    const ShellProcessResult result =
        RunProcessCaptured(ProbePath().string(), {"holds", marker.HandleValue(), marker.Name()}, kArgvEchoTimeout);

    EXPECT_EQ(result.exitCode, 0) << result.output;
    EXPECT_NE(result.output.find("holds=0"), std::string::npos) << result.output;
}
#endif

TEST(RunProcessCapturedTests, MissingExecutableFailsWithoutOutput)
{
    // A caller cannot tell "the tool ran and rejected the input" from "the tool
    // was never there" unless the second case is silent and non-zero.
    const ShellProcessResult result =
        RunProcessCaptured("ge_no_such_program_9f3c1a", {"arg"}, kArgvEchoTimeout);

    EXPECT_NE(result.exitCode, 0);
    EXPECT_TRUE(result.output.empty()) << result.output;
}

#if !defined(_WIN32)
TEST(RunProcessCapturedTests, RefusesAFileThatIsNotAProgramAndRunsNoShell)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp captured not a program"));
    const FilesThatAreNotPrograms files(directory.Path());
    const ScopedParentVariable path("PATH", directory.Path().c_str());

    for (const std::string& executable : files.Executables())
    {
        std::filesystem::remove(files.Marker());
        const ShellProcessResult result = RunProcessCaptured(executable, {"arg"}, kArgvEchoTimeout);

        EXPECT_NE(result.exitCode, 0) << executable;
        EXPECT_TRUE(result.output.empty()) << executable << ": " << result.output;
        EXPECT_FALSE(std::filesystem::exists(files.Marker())) << executable << " ran through a shell";
    }
}

TEST(RunProcessCapturedTests, StartsABareNameFromTheFirstPathFolderThatHoldsAProgram)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp captured bare name"));
    const ScopedParentVariable path("PATH", WritePathWithAFileThatCannotRunFirst(directory.Path()).c_str());

    const ShellProcessResult result = RunProcessCaptured(kArgvEchoName, {"found on PATH"}, kArgvEchoTimeout);

    EXPECT_EQ(result.exitCode, 0) << result.output;
    EXPECT_EQ(result.output, "[found on PATH]\n");
}

TEST(RunProcessCapturedTests, StartsAScriptThroughItsInterpreterLine)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp captured script"));
    const std::filesystem::path script = directory.Path() / "echo-arguments";
    WriteExecutableFile(script, kEchoArgumentsScript);

    const ShellProcessResult result = RunProcessCaptured(script.string(), {"two words", "say \"hi\""}, kArgvEchoTimeout);

    EXPECT_EQ(result.exitCode, 0) << result.output;
    EXPECT_EQ(result.output, "[two words]\n[say \"hi\"]\n");
}

TEST(RunProcessCapturedTests, TheChildGetsThisProcessEnvironment)
{
    const ScopedParentVariable kept("GE_CSP_KEPT", "kept");

    const ShellProcessResult result = RunProcessCaptured(ProbePath().string(), {"report", "GE_CSP_KEPT"}, kArgvEchoTimeout);

    EXPECT_EQ(result.exitCode, 0) << result.output;
    EXPECT_NE(result.output.find("[GE_CSP_KEPT=kept]\n"), std::string::npos) << result.output;
}
#endif

TEST(CancellableShellProcessTests, ArgvRunPassesArgumentsVerbatimWithoutAShell)
{
    const std::vector<std::string> arguments = {
        "literal;$(touch injected)", "a & echo injected", "two words", "", "say \"hi\"", "C:\\dir name\\",
    };
    ProcessLaunch launch;
    launch.Executable = ArgvEchoPath().string();
    launch.Arguments = arguments;
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    std::vector<std::string> expected;
    for (const std::string& argument : arguments)
        expected.push_back("[" + argument + "]");
    EXPECT_EQ(lines, expected);
}

TEST(CancellableShellProcessTests, ArgvRunAppliesEnvironmentEditsInTheWorkingDirectory)
{
    const ScopedParentVariable replaced("GE_CSP_REPLACED", "parent value");
    const ScopedParentVariable removed("GE_CSP_REMOVED", "parent value");
    const ScopedParentVariable kept("GE_CSP_KEPT", "kept");
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv cwd"));
    ProcessLaunch launch = ProbeLaunch({"report", "GE_CSP_REPLACED", "GE_CSP_REMOVED", "GE_CSP_KEPT", "GE_CSP_ADDED"});
    launch.WorkingDirectory = directory.Path();
    launch.Environment = {
        {"GE_CSP_REPLACED", "value with spaces"},
        {"GE_CSP_REMOVED", std::nullopt},
        {"GE_CSP_ADDED", "added"},
    };
    std::vector<std::string> expected = {
        "cwd=" + std::filesystem::canonical(directory.Path()).generic_string(),
        "[GE_CSP_REPLACED=value with spaces]",
        "[GE_CSP_REMOVED unset]",
        "[GE_CSP_KEPT=kept]",
        "[GE_CSP_ADDED=added]",
    };
#if defined(_WIN32)
    // Names are case-insensitive on Windows: unsetting one spelling removes the
    // variable whatever case this process inherited it in.
    const ScopedParentVariable mixed("Ge_Csp_Mixed", "parent value");
    launch.Arguments.push_back("GE_CSP_MIXED");
    launch.Environment.push_back({"GE_CSP_MIXED", std::nullopt});
    expected.push_back("[GE_CSP_MIXED unset]");
#endif
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, expected);
}

#if !defined(_WIN32)
// A shell reads an empty PATH entry as the current folder, so the text must not end in a separator.
TEST(CancellableShellProcessTests, PackageManagerPathHasNoEmptyEntryWhenThePathIsEmptyOrUnset)
{
    const std::string folders = "/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin";
    {
        const ScopedParentVariable path("PATH", "");
        EXPECT_EQ(PathWithPackageManagerFolders(), folders);
    }
    {
        const ScopedParentVariable path("PATH", nullptr);
        EXPECT_EQ(PathWithPackageManagerFolders(), folders);
    }
    {
        const ScopedParentVariable path("PATH", "/x");
        EXPECT_EQ(PathWithPackageManagerFolders(), folders + ":/x");
    }
}
#endif

TEST(CancellableShellProcessTests, ArgvRunRefusesAnEnvironmentEditWithoutAValidName)
{
    // An empty name would match Windows' "=C:=..." drive-directory entries.
    for (const std::string name : {"", "GE_CSP=SPLIT"})
    {
        ProcessLaunch launch = ProbeLaunch({"report", "GE_CSP_KEPT"});
        launch.Environment = {{name, std::nullopt}};
        std::vector<std::string> lines;

        const ShellProcessResult result = RunCollecting(launch, lines);

        EXPECT_EQ(result.exitCode, -1) << "[" << name << "]";
        EXPECT_TRUE(lines.empty()) << "[" << name << "]";
    }
}

TEST(CancellableShellProcessTests, ArgvRunReportsAFailedSpawnWithoutRunningAnything)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv spawn"));
    ProcessLaunch missingExecutable = ProbeLaunch({"streams"});
    missingExecutable.Executable = (directory.Path() / "no-such-program").string();
    ProcessLaunch missingDirectory = ProbeLaunch({"streams"});
    missingDirectory.WorkingDirectory = directory.Path() / "no-such-directory";

    for (const ProcessLaunch& launch : {missingExecutable, missingDirectory})
    {
        std::vector<std::string> lines;
        const ShellProcessResult result = RunCollecting(launch, lines);
        EXPECT_EQ(result.exitCode, -1) << launch.Executable << " in " << launch.WorkingDirectory.string();
        EXPECT_TRUE(lines.empty());
    }
}

#if !defined(_WIN32)
TEST(CancellableShellProcessTests, ArgvRunRefusesAFileThatIsNotAProgramAndRunsNoShell)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv not a program"));
    const FilesThatAreNotPrograms files(directory.Path());
    const ScopedParentVariable path("PATH", directory.Path().c_str());
    std::vector<std::string> executables = files.Executables();
    executables.push_back("ge-csp-no-such-program");

    for (const std::string& executable : executables)
    {
        std::filesystem::remove(files.Marker());
        ProcessLaunch launch;
        launch.Executable = executable;
        launch.Arguments = {"arg"};
        std::vector<std::string> lines;

        const ShellProcessResult result = RunCollecting(launch, lines);

        EXPECT_EQ(result.exitCode, -1) << executable;
        EXPECT_TRUE(lines.empty()) << executable;
        EXPECT_EQ(result.stderrTail, "") << executable;
        EXPECT_FALSE(std::filesystem::exists(files.Marker())) << executable << " ran through a shell";
    }
}

TEST(CancellableShellProcessTests, ArgvRunStartsABareNameFromTheFirstPathFolderThatHoldsAProgram)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv bare name"));
    const ScopedParentVariable path("PATH", WritePathWithAFileThatCannotRunFirst(directory.Path()).c_str());
    ProcessLaunch launch;
    launch.Executable = kArgvEchoName;
    launch.Arguments = {"found on PATH"};
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, std::vector<std::string>{"[found on PATH]"});
}

// A bare name starts from the PATH that the launch gives the child: this process's PATH holds a script of the same
// name that prints another line.
TEST(CancellableShellProcessTests, ArgvRunStartsABareNameFromTheLaunchPathAndNotFromThisProcessPath)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv launch path"));
    WriteExecutableFile(directory.Path() / kArgvEchoName, "#!/bin/sh\necho 'this process PATH'\n");
    const ScopedParentVariable path("PATH", directory.Path().c_str());
    ProcessLaunch launch;
    launch.Executable = kArgvEchoName;
    launch.Arguments = {"launch PATH"};
    launch.Environment = {{"PATH", ArgvEchoPath().parent_path().string()}};
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, std::vector<std::string>{"[launch PATH]"});
}

// A launch that removes PATH starts no bare name, also one that this process's PATH holds, and the log says that
// no PATH folder holds it, not that a file is missing.
TEST(CancellableShellProcessTests, ArgvRunStartsNoBareNameWhenTheLaunchRemovesPathAndSaysSo)
{
    const ScopedParentVariable path("PATH", ArgvEchoPath().parent_path().c_str());
    ProcessLaunch launch;
    launch.Executable = kArgvEchoName;
    launch.Arguments = {"started"};
    launch.Environment = {{"PATH", std::nullopt}};
    std::vector<std::string> lines;
    std::vector<std::string> log;
    ShellProcessResult result;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Error);
        result = RunCollecting(launch, lines);
        Logger::Log::Flush();
    }

    EXPECT_EQ(result.exitCode, -1);
    EXPECT_TRUE(lines.empty()) << lines.front();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                  log, std::string("no native program named ") + kArgvEchoName + " is in a PATH folder; not started"),
              1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(log, "errno="), 0u);
}

TEST(CancellableShellProcessTests, ArgvRunStartsAScriptThroughItsInterpreterLine)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv script"));
    ProcessLaunch launch;
    launch.Executable = (directory.Path() / "echo-arguments").string();
    launch.Arguments = {"two words", "say \"hi\""};
    WriteExecutableFile(launch.Executable, kEchoArgumentsScript);
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, (std::vector<std::string>{"[two words]", "[say \"hi\"]"}));
}
#endif

TEST(CancellableShellProcessTests, ArgvRunWritesTheStdinPayloadAndClosesIt)
{
    // Larger than any pipe buffer; the child reads all of it before it writes.
    std::string payload = "first line of the prompt\n";
    payload.append(3u * 1024u * 1024u, 'p');
    std::vector<std::string> lines;
    ProcessLaunch launch = ProbeLaunch({"stdin"});
    launch.StdinPayload = payload;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    const std::vector<std::string> expected = {
        "bytes=" + std::to_string(payload.size()),
        "first=first line of the prompt",
    };
    EXPECT_EQ(lines, expected);
}

TEST(CancellableShellProcessTests, ArgvRunStartsAStdinThreadOnlyOnWindowsAndOnlyForAPayload)
{
    CancellableShellProcess proc;
    std::vector<std::string> lines;
    const auto collect = [&lines](const std::string& line) { lines.push_back(line); };
    // A stdin that stays open would hang the child, so each run cancels at the deadline.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    const auto pastDeadline = [deadline] { return std::chrono::steady_clock::now() > deadline; };

    const ShellProcessResult empty = proc.Run(ProbeLaunch({"stdin"}), pastDeadline, collect);
    EXPECT_EQ(empty.exitCode, 0) << empty.stderrTail;
    EXPECT_EQ(GameEngine::CancellableShellProcessTestAccess::ThreadStarts(proc), 0u)
        << "a run with an empty stdin payload started a thread";

    ProcessLaunch withPayload = ProbeLaunch({"stdin"});
    withPayload.StdinPayload = "prompt\n";
    const ShellProcessResult written = proc.Run(withPayload, pastDeadline, collect);
    EXPECT_EQ(written.exitCode, 0) << written.stderrTail;
#if defined(_WIN32)
    // The Windows arm writes a payload on a thread: its anonymous pipes have no wait for write space.
    EXPECT_EQ(GameEngine::CancellableShellProcessTestAccess::ThreadStarts(proc), 1u);
#else
    // The POSIX arm writes a payload from the poll loop of Run().
    EXPECT_EQ(GameEngine::CancellableShellProcessTestAccess::ThreadStarts(proc), 0u)
        << "a run with a stdin payload started a thread";
#endif
    EXPECT_EQ(lines, (std::vector<std::string>{"bytes=0", "first=", "bytes=7", "first=prompt"}));
}

TEST(CancellableShellProcessTests, ArgvRunGivesTheChildEndOfInputForAnEmptyPayload)
{
    // The child reads stdin to its end. A stdin that stays open would hang it, so the run
    // cancels at the deadline and the test fails instead of stalling the suite.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    CancellableShellProcess proc;
    std::vector<std::string> lines;

    const ShellProcessResult result = proc.Run(
        ProbeLaunch({"stdin"}), [deadline] { return std::chrono::steady_clock::now() > deadline; },
        [&lines](const std::string& line) { lines.push_back(line); });

    EXPECT_FALSE(result.cancelled) << "the child did not see the end of its input";
    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, (std::vector<std::string>{"bytes=0", "first="}));
}

TEST(CancellableShellProcessTests, ArgvRunWritesStdinWhileTheChildWritesFirst)
{
    // The child writes more than a pipe buffer before it reads, and the payload is
    // more than a pipe buffer too: only a run that writes the payload while it
    // reads the output gets both through. Were that lost the run would hang until the watchdog kills it.
    constexpr std::size_t kLineBytes = 256u * 1024u;
    const std::string payload(3u * 1024u * 1024u, 'p');
    ProcessLaunch launch = ProbeLaunch({"write-then-read", std::to_string(kLineBytes)});
    launch.StdinPayload = payload;
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollectingKilledAfter30Seconds(launch, lines);

    EXPECT_FALSE(result.cancelled) << "the run deadlocked and the watchdog killed it";
    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    const std::vector<std::string> expected = {std::string(kLineBytes, 'o'), "bytes=" + std::to_string(payload.size())};
    EXPECT_EQ(lines, expected);
}

TEST(CancellableShellProcessTests, ArgvRunGetsAPayloadBackFromAChildThatEchoesWhileItReads)
{
    // The child writes back each piece as it reads it, and the payload is more than a pipe
    // buffer: a parent that waits in a write never reads the output that frees the child.
    // A watchdog kills a stalled run.
    constexpr std::size_t kLineCount = 16u * 1024u;
    std::vector<std::string> sent;
    std::string payload;
    for (std::size_t index = 0; index < kLineCount; ++index)
    {
        sent.push_back("line " + std::to_string(index) + std::string(48u, 'e'));
        payload += sent.back() + "\n";
    }
    ProcessLaunch launch = ProbeLaunch({"echo"});
    launch.StdinPayload = payload;
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollectingKilledAfter30Seconds(launch, lines);

    EXPECT_FALSE(result.cancelled) << "the run deadlocked and the watchdog killed it";
    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, sent);
}

TEST(CancellableShellProcessTests, ArgvRunEndsWithTheExitCodeOfAChildThatExitsWithoutReadingItsPayload)
{
    // The write fails on a broken pipe: the run must drain the output, report the exit
    // code and keep this process alive. A run that waits forever is cancelled at the deadline.
    ProcessLaunch launch = ProbeLaunch({"failed-tool", "no input read"});
    launch.StdinPayload.assign(1024u * 1024u, 'p');
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    CancellableShellProcess proc;
    std::vector<std::string> lines;

    const ShellProcessResult result = proc.Run(
        launch, [deadline] { return std::chrono::steady_clock::now() > deadline; },
        [&lines](const std::string& line) { lines.push_back(line); });

    EXPECT_FALSE(result.cancelled) << "the run did not end when the child exited";
    EXPECT_EQ(result.exitCode, 3) << result.stderrTail;
    ASSERT_FALSE(lines.empty());
    EXPECT_EQ(lines.front(), "no input read");
}

TEST(CancellableShellProcessTests, ArgvRunCancelEndsARunInTheMiddleOfItsPayload)
{
    // The child reads 4 KiB of a 1 MiB payload and then sleeps 30 s: the rest of the
    // payload waits for room in the pipe when the cancel comes.
    ProcessLaunch launch = ProbeLaunch({"read-then-sleep", "4096"});
    launch.StdinPayload.assign(1024u * 1024u, 'p');
    std::atomic<bool> sawRead{false};
    CancellableShellProcess proc;
    const auto begin = std::chrono::steady_clock::now();

    const ShellProcessResult result = proc.Run(
        launch, [&sawRead] { return sawRead.load(); },
        [&sawRead](const std::string& line) {
            if (line == "read=4096")
                sawRead.store(true);
        });
    const auto elapsed = std::chrono::steady_clock::now() - begin;

    EXPECT_TRUE(sawRead.load());
    EXPECT_TRUE(result.cancelled);
    EXPECT_LT(elapsed, std::chrono::seconds(10));  // the child sleeps 30 s unless killed
}

// POSIX only: the descriptor count, the thread CPU clock and three of the probe modes that these tests start exist off
// Windows only.
#if !defined(_WIN32)
namespace {
using GameEngine::Testing::OpenDescriptorCount;

// CPU seconds that the calling thread used.
double ThreadCpuSeconds()
{
    timespec now{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<double>(now.tv_sec) + static_cast<double>(now.tv_nsec) / 1e9;
}
} // namespace

// POSIX only: the Windows arm writes a payload on a thread, and a throw that leaves Run()
// while that thread runs ends the process.
TEST(CancellableShellProcessTests, ArgvRunLeavesNoChildAndNoPipeWhenTheLineCallbackThrows)
{
    ProcessLaunch launch = ProbeLaunch({"pid-sleep"});
    launch.StdinPayload.assign(1024u * 1024u, 'p');
    const int openBefore = OpenDescriptorCount();
    pid_t child = -1;
    CancellableShellProcess proc;
    const auto begin = std::chrono::steady_clock::now();

    EXPECT_THROW(proc.Run(launch, NeverCancel,
                          [&child](const std::string& line)
                          {
                              child = static_cast<pid_t>(std::stoi(line.substr(4)));  // "pid=<n>"
                              throw std::runtime_error("the line callback failed");
                          }),
                 std::runtime_error);
    const auto elapsed = std::chrono::steady_clock::now() - begin;

    EXPECT_LT(elapsed, std::chrono::seconds(10));  // the child sleeps 30 s unless killed
    ASSERT_GT(child, 0);
    errno = 0;
    EXPECT_EQ(::kill(child, 0), -1) << "the child is alive or not reaped";
    EXPECT_EQ(errno, ESRCH);
    EXPECT_EQ(OpenDescriptorCount(), openBefore) << "a pipe end was left open";

    ProcessLaunch again = ProbeLaunch({"stdin"});
    again.StdinPayload = "again\n";
    std::vector<std::string> lines;
    const ShellProcessResult second = proc.Run(again, NeverCancel, [&lines](const std::string& line) { lines.push_back(line); });
    EXPECT_EQ(second.exitCode, 0) << second.stderrTail;
    EXPECT_EQ(lines, (std::vector<std::string>{"bytes=6", "first=again"})) << "the object did not run again after the throw";
}

TEST(CancellableShellProcessTests, ArgvRunWaitsWithoutSpinningAfterTheChildClosesItsStdin)
{
    // The child closes its stdin unread and lives 1 s more. A write end kept in the poll
    // set after its pipe broke would wake the loop at once on each pass for that second.
    ProcessLaunch launch = ProbeLaunch({"stdin-closed", "1000"});
    launch.StdinPayload.assign(1024u * 1024u, 'p');
    std::vector<std::string> lines;
    const double cpuBefore = ThreadCpuSeconds();

    const ShellProcessResult result = RunCollecting(launch, lines);
    const double cpuSeconds = ThreadCpuSeconds() - cpuBefore;

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, (std::vector<std::string>{"closed"}));
    EXPECT_LT(cpuSeconds, 0.25) << "the run loop used the CPU while it waited on the child";
}

TEST(CancellableShellProcessTests, ArgvRunWaitsWithoutSpinningWhileThePayloadWaitsForRoom)
{
    // The child reads 4 KiB of a 1 MiB payload and no more; the run is cancelled after 1 s.
    // A poll loop that does not wait while the pipe is full uses the CPU for that second.
    ProcessLaunch launch = ProbeLaunch({"read-then-sleep", "4096"});
    launch.StdinPayload.assign(1024u * 1024u, 'p');
    CancellableShellProcess proc;
    const auto cancelAt = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    const double cpuBefore = ThreadCpuSeconds();

    const ShellProcessResult result = proc.Run(
        launch, [cancelAt] { return std::chrono::steady_clock::now() > cancelAt; }, [](const std::string&) {});
    const double cpuSeconds = ThreadCpuSeconds() - cpuBefore;

    EXPECT_TRUE(result.cancelled);
    EXPECT_LT(cpuSeconds, 0.05) << "the run loop used the CPU while the payload waited for room";
}

TEST(CancellableShellProcessTests, ArgvRunNeverWaitsInAWriteWhileTheChildWritesBetweenReads)
{
    // The child reads 4 KiB, writes more than a pipe buffer, then reads the rest. A pipe can
    // report room for a write that is smaller than the next chunk: a write end that blocks then
    // waits for room that the child never makes, and the watchdog kills the run.
    constexpr std::size_t kLineBytes = 256u * 1024u;
    const std::string payload(1024u * 1024u, 'p');
    ProcessLaunch launch = ProbeLaunch({"read-then-write", std::to_string(kLineBytes)});
    launch.StdinPayload = payload;
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollectingKilledAfter30Seconds(launch, lines);

    EXPECT_FALSE(result.cancelled) << "the run deadlocked and the watchdog killed it";
    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    const std::vector<std::string> expected = {std::string(kLineBytes, 'o'), "bytes=" + std::to_string(payload.size() - 4096u)};
    EXPECT_EQ(lines, expected);
}
#endif

TEST(CancellableShellProcessTests, ArgvRunReturnsWhenTheChildExitsThoughADescendantHoldsItsStdin)
{
    // The child hands its stdin to a descendant that lives 30 s, names it, then exits
    // without reading. The payload is more than a pipe buffer, so its write is still
    // pending when the child is gone; Run() must return while the descendant lives.
    ProcessLaunch launch = ProbeLaunch({"stdin-holder", "30000"});
    launch.StdinPayload.assign(1u * 1024u * 1024u, 'p');
    ProbeDescendant descendant;
    CancellableShellProcess proc;
    // On POSIX a run that waits for the descendant is cancelled at 10 s, while the descendant still lives. On Windows
    // shouldCancel is read only inside the read loop and the writer is waited for after it, so there a wrong wait lasts
    // until the descendant ends (30 s) and fails on IsAlive.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

    const ShellProcessResult result = proc.Run(
        launch, [deadline] { return std::chrono::steady_clock::now() > deadline; },
        [&descendant](const std::string& line) { descendant.OpenFromLine(line); });

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_FALSE(result.cancelled) << "Run() waited for the descendant that holds the child's stdin";
    ASSERT_TRUE(descendant.IsOpen()) << "the probe named no descendant";
    EXPECT_TRUE(descendant.IsAlive()) << "Run() waited for the descendant that holds the child's stdin";
}

#if defined(_WIN32)
TEST(CancellableShellProcessTests, ArgvRunChildInheritsOnlyItsOwnPipeEnds)
{
    const InheritableMarker marker;
    ASSERT_TRUE(marker.IsValid());
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(ProbeLaunch({"holds", marker.HandleValue(), marker.Name()}), lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, std::vector<std::string>{"holds=0"});
}

TEST(CancellableShellProcessTests, ArgvRunStartsABareNameFromTheLaunchPathAndNotFromTheCurrentFolder)
{
    ShellProcessResult result;
    std::vector<std::string> lines;

    RunWithACopyInTheCurrentFolder(kStandInName, LaunchPath::FolderWithACopy, result, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, std::vector<std::string>{"folder=on-path"});
}

TEST(CancellableShellProcessTests, ArgvRunStartsANameTypedWithExeFromTheLaunchPathAndNotFromTheCurrentFolder)
{
    ShellProcessResult result;
    std::vector<std::string> lines;

    RunWithACopyInTheCurrentFolder(std::string(kStandInName) + ".exe", LaunchPath::FolderWithACopy, result, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, std::vector<std::string>{"folder=on-path"});
}

// A launch without PATH finds no program: the start does not fall back to the system's own search.
TEST(CancellableShellProcessTests, ArgvRunStartsNothingWhenTheLaunchRemovesPath)
{
    ShellProcessResult result;
    std::vector<std::string> lines;

    RunWithACopyInTheCurrentFolder(kStandInName, LaunchPath::Removed, result, lines);

    EXPECT_EQ(result.exitCode, -1);
    EXPECT_TRUE(lines.empty()) << lines.front();
}

// A relative PATH entry names the current folder, which the search skips.
TEST(CancellableShellProcessTests, ArgvRunDoesNotStartTheCopyInTheCurrentFolderThroughADotOnPath)
{
    ShellProcessResult result;
    std::vector<std::string> lines;

    RunWithACopyInTheCurrentFolder(kStandInName, LaunchPath::CurrentFolder, result, lines);

    EXPECT_EQ(result.exitCode, -1);
    EXPECT_TRUE(lines.empty()) << lines.front();
}

// The start of package git and of the dotnet fallback: no launch edits, so the search reads this process's PATH.
// The Editor's current folder is the root of the open project, so the test makes a current folder of its own.
TEST(RunProcessCapturedTests, StartsABareNameFromPathAndNotFromTheCurrentFolder)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp captured current folder"));
    CopyProbeAsStandIn(directory.Path() / "current");
    CopyProbeAsStandIn(directory.Path() / "on-path");
    const GameEngine::Testing::ScopedEnvVar searchCurrentFolder(kSkipCurrentFolderVariable, "");
    const GameEngine::Testing::ScopedEnvVar path("PATH", GameEngine::PathToUtf8(directory.Path() / "on-path"));
    const GameEngine::TestUtils::ScopedCurrentPath current(directory.Path() / "current");
    ASSERT_TRUE(current.IsActive());

    const ShellProcessResult result = RunProcessCaptured(kStandInName, {"folder"}, kArgvEchoTimeout);

    EXPECT_EQ(result.exitCode, 0) << result.output;
    std::string output = result.output;
    output.erase(std::remove(output.begin(), output.end(), '\r'), output.end());
    EXPECT_EQ(output, "folder=on-path\n");
}

TEST(CancellableShellProcessTests, ArgvRunStartsABareNameFromAFolderThatOnlyTheLaunchAddsToPath)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv launch path"));
    CopyProbeAsStandIn(directory.Path() / "launch-only");
    ProcessLaunch launch;
    launch.Executable = kStandInName;
    launch.Arguments = {"folder"};
    launch.Environment = {{"PATH", GameEngine::PathToUtf8(directory.Path() / "launch-only")}};
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, std::vector<std::string>{"folder=launch-only"});
}

// The exit code of the stand-in that runs without a mode (ProcessStreamProbe).
constexpr int kStandInWithoutModeExitCode = 2;

// The shell searches the working folder that its caller gives, which holds nothing, and not this process's current
// folder, which holds the stand-in: the shell runs and fails, and the stand-in does not run.
TEST(CancellableShellProcessTests, ShellRunSearchesTheGivenWorkingFolderAndNotTheCurrentFolder)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp shell working folder"));
    CopyProbeAsStandIn(directory.Path() / "current");
    std::filesystem::create_directories(directory.Path() / "working");
    const GameEngine::Testing::ScopedEnvVar searchCurrentFolder(kSkipCurrentFolderVariable, "");
    const GameEngine::TestUtils::ScopedCurrentPath current(directory.Path() / "current");
    ASSERT_TRUE(current.IsActive());
    CancellableShellProcess proc;

    const ShellProcessResult result = proc.Run(kStandInName, directory.Path() / "working", NeverCancel, nullptr);

    EXPECT_NE(result.exitCode, ShellProcessResult::kNotStarted) << result.output;
    EXPECT_NE(result.exitCode, 0) << result.output;
    EXPECT_NE(result.exitCode, kStandInWithoutModeExitCode) << result.output;
}

// The shell prints its own command line for %CMDCMDLINE%; the current folder is an empty folder of the test. Its first
// word and the expected path are compared in the generic form, because the shell prints the native one.
TEST(CancellableShellProcessTests, ShellRunStartsTheCommandProcessorByItsFullPath)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp shell full path"));
    const GameEngine::TestUtils::ScopedCurrentPath current(directory.Path());
    ASSERT_TRUE(current.IsActive());
    CancellableShellProcess proc;

    const ShellProcessResult result = proc.Run("echo %CMDCMDLINE%", {}, NeverCancel, nullptr);

    const std::string expected = GameEngine::PathToUtf8(GameEngine::Platform::SystemFolderProgram(L"cmd.exe"));
    const std::string firstWord = result.output.substr(0, result.output.find(' '));
    EXPECT_FALSE(expected.empty());
    EXPECT_TRUE(GameEngine::EqualsIgnoreCase(GameEngine::PathToUtf8(GameEngine::PathFromUtf8(firstWord)), expected))
        << result.output;
}

namespace {
// A made-up variable: a second read of the command line puts its value in place of the argument that names it.
constexpr const char* kMarkVariable = "GE_STAND_IN_MARK_4C7E";
constexpr const char* kMarkArgument = "%GE_STAND_IN_MARK_4C7E%";

// A command script with a made-up name that only prints its first argument.
std::filesystem::path WriteCommandScriptStandIn(const std::filesystem::path& folder)
{
    const std::filesystem::path script = folder / "ge-csp-stand-in-4c7e.cmd";
    std::ofstream(script, std::ios::binary) << "@echo %~1\r\n";
    return script;
}
} // namespace

TEST(CancellableShellProcessTests, ArgvRunStartsNoCommandScriptGivenByItsFullPathAndStatesTheFix)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv command script"));
    ProcessLaunch launch;
    launch.Executable = GameEngine::PathToUtf8(WriteCommandScriptStandIn(directory.Path()));
    launch.Arguments = {kMarkArgument};
    launch.Environment = {{kMarkVariable, "read-again"}};
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, ShellProcessResult::kNotStarted);
    EXPECT_TRUE(lines.empty()) << lines.front();
    EXPECT_NE(result.startError.find("is a command script"), std::string::npos) << result.startError;
    EXPECT_NE(result.startError.find("Set the full path of the program's native .exe where it is named"),
              std::string::npos)
        << result.startError;
}

// The test changes the current folder because a relative path is read against it; the folder holds a copy of the
// probe under a made-up name.
TEST(CancellableShellProcessTests, ArgvRunStartsNothingForARelativePathWithAFolderAndStatesTheFix)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp argv relative path"));
    CopyProbeAsStandIn(directory.Path() / "tools");
    const GameEngine::TestUtils::ScopedCurrentPath current(directory.Path());
    ASSERT_TRUE(current.IsActive());
    ProcessLaunch launch;
    launch.Executable = std::string("tools/") + kStandInName + ".exe";
    launch.Arguments = {"folder"};
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, ShellProcessResult::kNotStarted);
    EXPECT_TRUE(lines.empty()) << lines.front();
    EXPECT_NE(result.startError.find("it is a relative path"), std::string::npos) << result.startError;
    EXPECT_NE(result.startError.find("Set the full path of the program's native .exe where it is named"),
              std::string::npos)
        << result.startError;
}

TEST(RunProcessCapturedTests, StartsNoCommandScriptGivenByItsFullPath)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("csp captured command script"));
    const std::filesystem::path script = WriteCommandScriptStandIn(directory.Path());
    const GameEngine::Testing::ScopedEnvVar mark(kMarkVariable, "read-again");

    const ShellProcessResult result =
        RunProcessCaptured(GameEngine::PathToUtf8(script), {kMarkArgument}, kArgvEchoTimeout);

    EXPECT_EQ(result.exitCode, ShellProcessResult::kNotStarted);
    EXPECT_TRUE(result.output.empty()) << result.output;
}
#endif

TEST(CancellableShellProcessTests, ArgvRunKeepsStderrOutOfTheLineStream)
{
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(ProbeLaunch({"streams"}), lines);

    EXPECT_EQ(result.exitCode, 0);
    EXPECT_EQ(lines, std::vector<std::string>{"to-stdout"});
    EXPECT_TRUE(result.output.empty()) << "the argv Run hands lines to the callback and keeps none";
    EXPECT_NE(result.stderrTail.find("to-stderr"), std::string::npos) << result.stderrTail;
}

TEST(CancellableShellProcessTests, ArgvRunGivesBothStreamsInWriteOrderWhenStderrJoinsStdout)
{
    ProcessLaunch launch = ProbeLaunch({"interleaved"});
    std::vector<std::string> apart;
    const ShellProcessResult separate = RunCollecting(launch, apart);
    EXPECT_EQ(separate.exitCode, 0);
    EXPECT_EQ(apart, (std::vector<std::string>{"out 1", "out 2"}));
    EXPECT_NE(separate.stderrTail.find("err 1"), std::string::npos) << separate.stderrTail;

    launch.StderrJoinsStdout = true;
    std::vector<std::string> joined;
    const ShellProcessResult merged = RunCollecting(launch, joined);
    EXPECT_EQ(merged.exitCode, 0);
    EXPECT_EQ(joined, (std::vector<std::string>{"out 1", "err 1", "out 2"}));
    EXPECT_TRUE(merged.stderrTail.empty()) << merged.stderrTail;
}

TEST(CancellableShellProcessTests, ArgvRunDropsOnlyTheCarriageReturnThatEndsALine)
{
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(ProbeLaunch({"carriage-returns"}), lines);

    EXPECT_EQ(result.exitCode, 0);
    EXPECT_EQ(lines, (std::vector<std::string>{"a\rb", "c"}));
}

TEST(CancellableShellProcessTests, ArgvRunReportsAnOverCapLineInsteadOfTruncatingIt)
{
    std::vector<std::string> atCap;
    const ShellProcessResult fits =
        RunCollecting(ProbeLaunch({"line", std::to_string(kMaxProcessStdoutLineBytes)}), atCap);
    ASSERT_EQ(atCap.size(), 3u);
    EXPECT_EQ(atCap[1].size(), kMaxProcessStdoutLineBytes);
    EXPECT_EQ(fits.overlongStdoutLines, 0u);

    std::vector<std::string> overCap;
    const ShellProcessResult over =
        RunCollecting(ProbeLaunch({"line", std::to_string(kMaxProcessStdoutLineBytes + 1u)}), overCap);
    EXPECT_EQ(overCap, (std::vector<std::string>{"before", "after"}));
    EXPECT_EQ(over.overlongStdoutLines, 1u);
    EXPECT_EQ(over.exitCode, 0);
}

TEST(CancellableShellProcessTests, ArgvRunBoundsTheStderrTail)
{
    std::vector<std::string> lines;
    const ShellProcessResult flood =
        RunCollecting(ProbeLaunch({"stderr-flood", std::to_string(3u * kProcessStderrTailBytes)}), lines);
    EXPECT_EQ(lines, std::vector<std::string>{"done"});
    EXPECT_EQ(flood.stderrTail.size(), kProcessStderrTailBytes);
    EXPECT_TRUE(flood.stderrTail.ends_with("END")) << flood.stderrTail.substr(flood.stderrTail.size() - 16);
}

// The caller builds the payload, so its size is the caller's bound: Run() writes all of it.
TEST(CancellableShellProcessTests, ArgvRunWritesALargeStdinPayloadWhole)
{
    constexpr std::size_t kLargePayloadBytes = 24u * 1024u * 1024u;
    ProcessLaunch launch = ProbeLaunch({"stdin"});
    launch.StdinPayload = "first\n";
    launch.StdinPayload.append(kLargePayloadBytes, 'p');
    std::vector<std::string> lines;

    const ShellProcessResult result = RunCollecting(launch, lines);

    EXPECT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(lines, (std::vector<std::string>{"bytes=" + std::to_string(launch.StdinPayload.size()), "first=first"}));
}

TEST(CancellableShellProcessTests, ArgvRunKillMidRunEndsTheChildPromptly)
{
    CancellableShellProcess proc;
    std::atomic<bool> started{false};
    std::thread killer([&] {
        while (!started.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        proc.Kill();
    });
    const auto begin = std::chrono::steady_clock::now();

    const ShellProcessResult result =
        proc.Run(ProbeLaunch({"sleep"}), NeverCancel, [&started](const std::string&) { started.store(true); });
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    killer.join();

    EXPECT_TRUE(result.cancelled);
    EXPECT_NE(result.exitCode, 0);
    EXPECT_LT(elapsed, std::chrono::seconds(10));  // the probe sleeps 30 s unless killed
}
