#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine {

namespace Platform {
struct EnvironmentEdit;
class ProcessTree;
}

// Result of running a shell command through CancellableShellProcess.
struct ShellProcessResult
{
    static constexpr int kNotStarted = -1;  // the exitCode of a process that never started
    int         exitCode = kNotStarted;  // process exit code; kNotStarted if the process never started (POSIX RunProcessCaptured: 127)
    std::string output;         // merged output of the shell Run (with "2>&1"), RunProcessCaptured and
                                // BuildPipeline::RunProcess; the argv Run leaves it empty
    bool        cancelled = false;  // true if the child was terminated by cancellation
    std::string stderrTail;     // argv Run only: the last kProcessStderrTailBytes of stderr; empty when
                                // ProcessLaunch::StderrJoinsStdout
    std::size_t overlongStdoutLines = 0;  // argv Run only: lines of the line stream dropped for
                                          // exceeding kMaxProcessStdoutLineBytes
    std::string startError;     // argv Run only: why the program did not start and the fix, when PATH holds its
                                // name only as a command script, a given path is refused or Windows does not let
                                // the created process run; else empty
};

/// The longest stdout line the argv Run() hands to its line callback: 1 MiB. A longer
/// line is dropped whole and counted in ShellProcessResult::overlongStdoutLines, never
/// cut, so a line-framed parser never sees a truncated record.
inline constexpr std::size_t kMaxProcessStdoutLineBytes = 1024u * 1024u;
/// How much of the child's stderr the argv Run() keeps: the last 16 KiB.
inline constexpr std::size_t kProcessStderrTailBytes = 16u * 1024u;

/// What the argv overload of CancellableShellProcess::Run() starts.
struct ProcessLaunch
{
    /// The program to run. A bare name starts the first native program in the absolute folders of the child's PATH, with
    /// Environment applied (Platform::FindPrograms), never one in the current folder. A path with a folder starts the
    /// file that it names; on Windows only a full path of a native program or an app alias, never a script.
    std::string Executable;
    /// Passed to the child verbatim, one argv entry each; no shell parses them.
    std::vector<std::string> Arguments;
    /// The child's working directory; empty inherits this process's.
    std::filesystem::path WorkingDirectory;
    /// Applied in order to this process's environment to form the child's; a name
    /// that is empty or holds '=' refuses the launch.
    std::vector<Platform::EnvironmentEdit> Environment;
    /// Written to the child's stdin while its output is read, then the stdin is closed; empty gives an immediate end of
    /// input. Off Windows, Run() writes it from its own poll loop and starts no thread; on Windows a thread writes it.
    /// What the child has not read when it exits is dropped.
    std::string StdinPayload;
    /// When true, the child's stderr is its stdout pipe: `onLine` gets the lines of both streams in the order the
    /// child wrote them, and ShellProcessResult::stderrTail stays empty. When false, `onLine` gets stdout only.
    bool StderrJoinsStdout = false;
    /// When true, a canceled Run() ends all that the child started and waits at most 2 s for it; on Windows the end of
    /// this process ends it too. Off Windows the child has its own session: no terminal input and no Ctrl+C. Leave it
    /// false for a program that can start a server of other builds: dotnet, and cmake on Windows (kCancelEndsCMakeTree).
    bool CancelEndsProcessTree = false;
};

/// ProcessLaunch::CancelEndsProcessTree of a cmake launch. False on Windows because of BuildPipeline::CompilePlayer: its
/// first compiler can start mspdbsrv.exe, the one server that then writes the debug files of all builds of the user. The
/// build of a C++ module is no reason: NativeBuildLock ends all that the build started, with or without a cancel.
#if defined(_WIN32)
inline constexpr bool kCancelEndsCMakeTree = false;
#else
inline constexpr bool kCancelEndsCMakeTree = true;
#endif

// Runs an executable directly (no shell), captures merged stdout/stderr, and waits for it to exit. A name without
// a folder is searched as ProcessLaunch::Executable states, in this process's PATH. On POSIX a file that the
// system cannot run (text without a "#!" line, an empty file) does not start: `exitCode` is 127, the output is empty,
// and no shell runs it.
//
// Arguments are passed to the child verbatim (no shell parsing), so paths and
// other values containing spaces or shell metacharacters need no quoting and
// cannot be interpreted as commands.
//
// If `timeout` is non-zero and the child has not exited by then, it is forcibly
// terminated; the returned result has `cancelled == true` and a non-zero
// `exitCode`. A zero timeout (the default) waits indefinitely.
ShellProcessResult RunProcessCaptured(const std::string& executable,
                                      const std::vector<std::string>& arguments,
                                      std::chrono::milliseconds timeout = std::chrono::milliseconds::zero());

/// The interpreter that FindPythonExecutable found, or why it found none.
struct PythonExecutableSearch
{
    std::filesystem::path Executable;  ///< Empty when there is no usable interpreter.
    std::string Error;                 ///< The cause and the fix, for the user; empty when Executable is set.
};

/// The Python 3 interpreter that engine tools start: GE_PYTHON when it is not empty (an error when it
/// is relative or not a file), else the first Python program that Platform::FindPrograms finds in PATH (on macOS,
/// the package-manager prefixes first), never a Windows app execution alias. Starts no process.
PythonExecutableSearch FindPythonExecutable();

#if !defined(_WIN32)
/// The PATH for a tool's child (ProcessLaunch::Environment): the package-manager folders that a Finder-launched
/// Editor's PATH lacks (/opt/homebrew/bin, /usr/local/bin, /usr/bin, /bin), then this process's PATH.
/// Declared only off Windows, as its folder list is.
std::string PathWithPackageManagerFolders();
#endif

// Runs a child process with live output and cancellation: an executable with literal arguments (the export's
// tools, the AI Assistant's CLI sessions) or a shell command for a step that needs the shell. Run() blocks on the
// caller's thread; Kill() may be called from any thread.
class CancellableShellProcess
{
public:
    CancellableShellProcess();
    ~CancellableShellProcess();

    CancellableShellProcess(const CancellableShellProcess&) = delete;
    CancellableShellProcess& operator=(const CancellableShellProcess&) = delete;

    // Runs `command` through the platform shell (cmd /C on Windows, /bin/sh -c on POSIX) in `workingDirectory`, which
    // cmd.exe searches first for a bare name (empty inherits this process's), and merges its output. `onLine` gets each
    // line without its ending; `shouldCancel` is polled, and true or Kill() ends the child with the output so far. Off
    // Windows it is a launch of the shell through the Run() below: the end of input is immediate, and a cancel ends all
    // that the command started (ProcessLaunch::CancelEndsProcessTree).
    ShellProcessResult Run(const std::string& command,
                           const std::filesystem::path& workingDirectory,
                           std::function<bool()> shouldCancel,
                           std::function<void(const std::string& line)> onLine);

    /// Runs `launch.Executable` with no shell until it exits; each stdout line (and stderr line when StderrJoinsStdout) goes to `onLine` without its line ending,
    /// a line over kMaxProcessStdoutLineBytes is dropped and counted, and stderrTail keeps the end of stderr when it is not joined. exitCode is kNotStarted when it cannot start (off Windows
    /// also for a file it cannot run). A throw from `onLine` kills and reaps the child off Windows; on Windows it ends this process, or with no payload leaves the child running.
    ShellProcessResult Run(const ProcessLaunch& launch,
                           std::function<bool()> shouldCancel,
                           std::function<void(const std::string& line)> onLine);

    // Terminate the currently-running child, if any. Thread-safe; a no-op when
    // no child is running.
    void Kill();

private:
    // The runner tests read m_ThreadStarts through CancellableShellProcessTestAccess.
    friend struct CancellableShellProcessTestAccess;

    void TerminateChildLocked();  // call with m_HandleMutex held

    std::mutex        m_HandleMutex;        // guards the live child handle/pid
    std::atomic<bool> m_KillRequested{false};
    std::size_t       m_ThreadStarts = 0;   // threads that Run() started on this object; only Run() changes it

#if defined(_WIN32)
    void* m_ProcessHandle = nullptr;        // HANDLE; nullptr when idle
    std::unique_ptr<Platform::ProcessTree> m_ProcessTree;  // holds the live child when a cancel ends its process tree
#else
    int ReapChildLocked();                  // waits for the child, returns its exit code; call with m_HandleMutex held

    int   m_Pid = -1;                       // child pid; -1 when idle
    bool  m_CancelEndsProcessTree = false;  // ProcessLaunch::CancelEndsProcessTree of the live child
#endif
};

} // namespace GameEngine
