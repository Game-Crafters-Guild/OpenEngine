#include "Engine/Build/CancellableShellProcess.h"

#include "Logger/Logger.h"
#include "Platform/Process.h"
#include "Platform/ProcessTree.h"
#include "Platform/ProgramStart.h"
#include "Platform/WideText.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <algorithm>
#  include <windows.h>
#else
#  include <algorithm>
#  include <cerrno>
#  include <fcntl.h>
#  include <limits>
#  include <poll.h>
#  include <pthread.h>
#  include <signal.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace GameEngine {

namespace {

#if defined(_WIN32)
// Splits incoming bytes into lines for the per-line callback while accumulating
// the raw text into `output`. Newlines/carriage-returns are preserved in
// `output` but stripped from the lines handed to `onLine`.
struct OutputSink
{
    std::string& output;
    const std::function<void(const std::string&)>& onLine;
    std::string pending;

    void Consume(const char* data, std::size_t count)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            const char c = data[i];
            output.push_back(c);
            if (c == '\n')
            {
                if (onLine) onLine(pending);
                pending.clear();
            }
            else if (c != '\r')
            {
                pending.push_back(c);
            }
        }
    }

    void Flush()
    {
        if (!pending.empty() && onLine)
            onLine(pending);
        pending.clear();
    }
};
#endif

// Splits the argv Run's stdout into lines for `onLine`, each without its line
// ending ("\n" or "\r\n"; any other '\r' is part of the line). A line that grows
// past kMaxProcessStdoutLineBytes is dropped up to its newline and counted, so the
// callback only ever sees whole lines. Nothing is kept once a line is delivered.
struct CappedLineSink
{
    std::size_t& overlongLines;
    const std::function<void(const std::string&)>& onLine;
    std::string pending;
    bool overlong = false;
    bool carriageReturn = false;  // a '\r' held back until the next byte shows whether it ends the line

    void Consume(const char* data, std::size_t count)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            const char c = data[i];
            if (c == '\n')
            {
                EndLine();
                continue;
            }
            if (carriageReturn)
            {
                carriageReturn = false;
                Append('\r');
            }
            if (c == '\r')
                carriageReturn = true;
            else
                Append(c);
        }
    }

    void Flush()
    {
        if (!pending.empty() || overlong)
            EndLine();
    }

private:
    void Append(char c)
    {
        if (overlong)
            return;
        if (pending.size() == kMaxProcessStdoutLineBytes)
        {
            overlong = true;
            pending.clear();
            return;
        }
        pending.push_back(c);
    }

    void EndLine()
    {
        if (overlong)
        {
            ++overlongLines;
            overlong = false;
        }
        else if (onLine)
        {
            onLine(pending);
        }
        pending.clear();
        carriageReturn = false;
    }
};

// Keeps the last kProcessStderrTailBytes of the child's stderr.
void AppendToTail(std::string& tail, const char* data, std::size_t count)
{
    tail.append(data, count);
    if (tail.size() > 2 * kProcessStderrTailBytes)
        tail.erase(0, tail.size() - kProcessStderrTailBytes);
}

void TrimTail(std::string& tail)
{
    if (tail.size() > kProcessStderrTailBytes)
        tail.erase(0, tail.size() - kProcessStderrTailBytes);
}

constexpr int kPollMs = 15;  // cancellation responsiveness while waiting on output
// How long a canceled run waits for the end of its process tree, so that it does not hold up a quit. The end of the
// child is not enough: cmake ends at once, but Ninja first stops its compilers.
constexpr std::chrono::milliseconds kCancelWait{2000};
constexpr std::size_t kStdinChunkBytes = 64u * 1024u;
// The fix that a refused start states: a setting, an environment variable or a manifest names the program, or PATH
// holds it only as a command script.
constexpr std::string_view kSetTheNativeProgram =
    "Set the full path of the program's native .exe where it is named (a setting, an environment variable or a "
    "manifest), or install the native program.";

// The file that a start executes for an executable name, or why there is none.
struct ProgramToExecute
{
    // Empty when nothing starts. In the native form: cmd.exe reads a '/' in its own path as a switch.
    std::filesystem::path Program;
    std::string Error;  // the cause and the fix when a command script or a refused path is all there is; else empty
};

#if defined(_WIN32)
// A path with a folder starts only the native program or the app alias that it names (Platform::ClassifyGivenProgram).
ProgramToExecute GivenProgramToExecute(const std::string& executable)
{
    Platform::GivenProgram given = Platform::ClassifyGivenProgram(PathFromUtf8(executable));
    if (given.Kind == Platform::GivenProgramKind::Executable ||
        given.Kind == Platform::GivenProgramKind::AppExecutionAlias)
        return {std::move(given.Path), {}};
    return {{}, "Could not start '" + executable + "': " + std::string(Platform::GivenProgramRefusal(given.Kind)) +
                    ". " + std::string(kSetTheNativeProgram)};
}
#else
// A path with a folder starts as given.
ProgramToExecute GivenProgramToExecute(const std::string& executable)
{
    return {PathFromUtf8(executable), {}};
}
#endif

// A path with a folder goes to GivenProgramToExecute. A bare name is the first native program that
// Platform::FindPrograms finds in the PATH folders that the child gets, never in the current folder; a command script
// is not started, because cmd.exe reads its arguments again.
ProgramToExecute FindProgramToExecute(const std::string& executable,
                                      std::span<const Platform::EnvironmentEdit> environment)
{
    if (PathFromUtf8(executable).has_parent_path())
        return GivenProgramToExecute(executable);
    std::string script;
    for (const Platform::FoundProgram& found : Platform::FindPrograms(executable, Platform::PathFolders(environment)))
    {
        if (found.Kind == Platform::FoundProgramKind::Executable)
            return {std::filesystem::path(found.Path).make_preferred(), {}};
        if (found.Kind == Platform::FoundProgramKind::CommandScript && script.empty())
            script = PathToUtf8(found.Path);
    }
    if (script.empty())
        return {};
    return {{}, "Could not start '" + executable + "': PATH holds it only as the command script " + script +
                    ", which runs through cmd.exe. " + std::string(kSetTheNativeProgram)};
}

// Logs why `executable` did not start: the search's cause, or that no PATH folder holds a program of that name.
void LogProgramNotFound(std::string_view caller, const std::string& executable, const ProgramToExecute& program)
{
    if (program.Error.empty())
        Logger::Log::Error("{} no native program named {} is in a PATH folder; not started", caller, executable);
    else
        Logger::Log::Error("{} {}", caller, program.Error);
}

} // namespace

CancellableShellProcess::CancellableShellProcess() = default;

CancellableShellProcess::~CancellableShellProcess()
{
    Kill();
}

void CancellableShellProcess::Kill()
{
    m_KillRequested.store(true);
    std::lock_guard<std::mutex> lock(m_HandleMutex);
    TerminateChildLocked();
}

#if defined(_WIN32)

namespace {
// One anonymous pipe between this process and the child. Both ends are created
// non-inheritable and only the child's end is then marked, so the end this
// process keeps can never leak into a child another thread starts meanwhile.
struct ChildPipe
{
    HANDLE Read = nullptr;
    HANDLE Write = nullptr;

    bool Create(bool parentReads)
    {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;
        if (!::CreatePipe(&Read, &Write, &sa, 0))
            return false;
        return ::SetHandleInformation(parentReads ? Write : Read, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) != 0;
    }

    void Close()
    {
        CloseEnd(Read);
        CloseEnd(Write);
    }

    static void CloseEnd(HANDLE& handle)
    {
        if (handle)
            ::CloseHandle(handle);
        handle = nullptr;
    }
};

// Reads what `pipe` holds without blocking. Clears `open` once the write end is
// closed and nothing is buffered. Returns the bytes read.
std::size_t ReadAvailable(HANDLE pipe, bool& open, char* buffer, std::size_t capacity)
{
    if (!open)
        return 0;
    DWORD avail = 0;
    if (!::PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr))
    {
        open = false;
        return 0;
    }
    if (avail == 0)
        return 0;
    const DWORD toRead = avail < capacity ? avail : static_cast<DWORD>(capacity);
    DWORD got = 0;
    if (!::ReadFile(pipe, buffer, toRead, &got, nullptr))
    {
        open = false;
        return 0;
    }
    return got;
}

// Appends to `output` all that `pipe` holds now, without blocking.
void AppendAvailable(HANDLE pipe, bool& open, std::string& output)
{
    char buffer[4096];
    while (const std::size_t got = ReadAvailable(pipe, open, buffer, sizeof(buffer)))
        output.append(buffer, got);
}

// Writes the payload to the child's stdin, then closes it so the child sees the
// end of input. Stops early when the write fails or `childGone` is set: another
// process that holds the read end (a descendant that inherited the child's stdin,
// or a process another thread of this one started with CreateProcess(TRUE) while
// the handle was inheritable) keeps a write blocked after the child exits, so
// Run() sets the flag and cancels the blocked write.
void WriteStdin(HANDLE pipe, const std::string& payload, const std::atomic<bool>& childGone)
{
    std::size_t offset = 0;
    while (offset < payload.size() && !childGone.load())
    {
        const std::size_t remaining = payload.size() - offset;
        const DWORD chunk = static_cast<DWORD>(remaining < kStdinChunkBytes ? remaining : kStdinChunkBytes);
        DWORD written = 0;
        if (!::WriteFile(pipe, payload.data() + offset, chunk, &written, nullptr))
            break;
        offset += written;
    }
    ::CloseHandle(pipe);
}

// The end of a run whose launch holds the process tree. All that the child left behind goes on after a run that was
// not canceled; a canceled run is over when it has ended.
void FinishProcessTree(Platform::ProcessTree& tree, bool cancelled, const std::string& executable)
{
    if (!cancelled)
    {
        tree.Release();
        return;
    }
    tree.Terminate();  // also for a cancel that came after the end of the child
    if (!tree.WaitUntilEnded(kCancelWait))
        Logger::Log::Warning("[CancellableShellProcess] a program that {} started does not end after the cancel",
                             executable);
}
} // namespace

ShellProcessResult RunProcessCaptured(const std::string& executable,
                                      const std::vector<std::string>& arguments,
                                      std::chrono::milliseconds timeout)
{
    ShellProcessResult result;
    const ProgramToExecute program = FindProgramToExecute(executable, {});
    if (program.Program.empty())
    {
        LogProgramNotFound("[RunProcessCaptured]", executable, program);
        return result;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!::CreatePipe(&readPipe, &writePipe, &sa, 0))
    {
        Logger::Log::Error("[RunProcessCaptured] CreatePipe failed (err={})", ::GetLastError());
        return result;
    }
    ::SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    std::wstring commandLine = Platform::QuoteWindowsArgument(program.Program.wstring());
    for (const std::string& arg : arguments)
    {
        commandLine.push_back(L' ');
        commandLine += Platform::QuoteWindowsArgument(Platform::Utf8ToWide(arg));
    }
    Platform::ProgramStart start;
    start.CommandLine = std::move(commandLine);
    start.Stdout = writePipe;
    start.Stderr = writePipe;
    start.CreationFlags = CREATE_NO_WINDOW;
    PROCESS_INFORMATION pi{};
    const bool created = Platform::StartProgram(std::move(start), pi);
    ::CloseHandle(writePipe);

    if (!created)
    {
        Logger::Log::Error("[RunProcessCaptured] CreateProcess failed (err={})", ::GetLastError());
        ::CloseHandle(readPipe);
        return result;
    }
    ::CloseHandle(pi.hThread);

    const bool useTimeout = timeout > std::chrono::milliseconds::zero();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool timedOut = false;

    // Anonymous pipes don't support overlapped reads, so poll with PeekNamedPipe
    // (non-blocking) to keep the wait interruptible by the timeout instead of
    // blocking forever inside ReadFile.
    bool pipeOpen = true;
    constexpr DWORD kPollIntervalMs = 25;
    for (;;)
    {
        AppendAvailable(readPipe, pipeOpen, result.output);

        DWORD waitMs = kPollIntervalMs;
        if (useTimeout)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                timedOut = true;
                break;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            if (remaining < waitMs)
                waitMs = static_cast<DWORD>(remaining);
        }

        const DWORD waited = ::WaitForSingleObject(pi.hProcess, waitMs);
        if (waited == WAIT_OBJECT_0)
        {
            AppendAvailable(readPipe, pipeOpen, result.output);  // capture anything buffered after exit
            break;
        }
    }

    if (timedOut)
    {
        ::TerminateProcess(pi.hProcess, 1);
        ::WaitForSingleObject(pi.hProcess, INFINITE);
        result.cancelled = true;
    }

    DWORD exitCode = 0;
    ::GetExitCodeProcess(pi.hProcess, &exitCode);
    result.exitCode = static_cast<int>(exitCode);

    ::CloseHandle(pi.hProcess);
    ::CloseHandle(readPipe);
    return result;
}

void CancellableShellProcess::TerminateChildLocked()
{
    if (m_ProcessTree)
        m_ProcessTree->Terminate();
    if (m_ProcessHandle)
        ::TerminateProcess(static_cast<HANDLE>(m_ProcessHandle), 1);
}

ShellProcessResult CancellableShellProcess::Run(const std::string& command,
                                                const std::filesystem::path& workingDirectory,
                                                std::function<bool()> shouldCancel,
                                                std::function<void(const std::string& line)> onLine)
{
    ShellProcessResult result;
    m_KillRequested.store(false);
    // By its full path: the search for a bare name reads the current folder, the root of the open project, first.
    const std::filesystem::path commandProcessor = Platform::SystemFolderProgram(L"cmd.exe");
    if (commandProcessor.empty())
    {
        Logger::Log::Error("[CancellableShellProcess] the system gives no system folder; cmd.exe not started");
        return result;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!::CreatePipe(&readPipe, &writePipe, &sa, 0))
    {
        Logger::Log::Error("[CancellableShellProcess] CreatePipe failed (err={})", ::GetLastError());
        return result;
    }
    // The parent's read end must not be inherited by the child.
    ::SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    // /S + outer quotes: cmd strips exactly the first and last quote and runs the
    // remainder verbatim, so complex commands (with their own quoting / "2>&1")
    // pass through unmangled.
    Platform::ProgramStart start;
    start.CommandLine =
        Platform::QuoteWindowsArgument(commandProcessor.native()) + L" /S /C \"" + Platform::Utf8ToWide(command) + L"\"";
    start.WorkingDirectory = workingDirectory.wstring();
    start.Stdin = ::GetStdHandle(STD_INPUT_HANDLE);
    start.Stdout = writePipe;
    start.Stderr = writePipe;
    start.CreationFlags = CREATE_NO_WINDOW;
    PROCESS_INFORMATION pi{};
    const bool created = Platform::StartProgram(std::move(start), pi);
    // The child holds its own write-end copy; close ours so ReadFile sees EOF on exit.
    ::CloseHandle(writePipe);

    if (!created)
    {
        Logger::Log::Error("[CancellableShellProcess] CreateProcess failed (err={})", ::GetLastError());
        ::CloseHandle(readPipe);
        return result;
    }
    ::CloseHandle(pi.hThread);

    {
        std::lock_guard<std::mutex> lock(m_HandleMutex);
        m_ProcessHandle = pi.hProcess;
        if (m_KillRequested.load())
        {
            result.cancelled = true;
            TerminateChildLocked();  // Kill() raced ahead of process creation
        }
    }

    OutputSink sink{ result.output, onLine, {} };
    bool exited = false;
    for (;;)
    {
        // Poll cancellation every iteration — including while output is streaming
        // — so a chatty child (cmake/compiler) can still be cancelled promptly.
        if (!result.cancelled && ((shouldCancel && shouldCancel()) || m_KillRequested.load()))
        {
            result.cancelled = true;
            std::lock_guard<std::mutex> lock(m_HandleMutex);
            TerminateChildLocked();
        }

        DWORD avail = 0;
        const BOOL peekOk = ::PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr);
        if (peekOk && avail > 0)
        {
            char buf[4096];
            const DWORD toRead = avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf));
            DWORD got = 0;
            if (::ReadFile(readPipe, buf, toRead, &got, nullptr) && got > 0)
            {
                sink.Consume(buf, got);
                continue;
            }
            break;  // read failed / broken pipe
        }
        if (!peekOk)
            break;  // write end closed and nothing buffered
        if (exited)
            break;  // drained everything after exit
        if (::WaitForSingleObject(pi.hProcess, kPollMs) == WAIT_OBJECT_0)
            exited = true;  // loop once more to drain any final bytes
    }
    sink.Flush();

    ::WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 0;
    ::GetExitCodeProcess(pi.hProcess, &exitCode);
    result.exitCode = static_cast<int>(exitCode);

    {
        std::lock_guard<std::mutex> lock(m_HandleMutex);
        result.cancelled = result.cancelled || m_KillRequested.load();
        m_ProcessHandle = nullptr;
    }
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(readPipe);
    return result;
}

ShellProcessResult CancellableShellProcess::Run(const ProcessLaunch& launch,
                                                std::function<bool()> shouldCancel,
                                                std::function<void(const std::string& line)> onLine)
{
    ShellProcessResult result;
    m_KillRequested.store(false);
    std::optional<std::wstring> environmentBlock = Platform::BuildChildEnvironmentBlock(launch.Environment);
    if (!environmentBlock)
    {
        Logger::Log::Error("[CancellableShellProcess] an environment edit's name is empty or contains '='; {} not started",
                           launch.Executable);
        return result;
    }
    const ProgramToExecute program = FindProgramToExecute(launch.Executable, launch.Environment);
    if (program.Program.empty())
    {
        LogProgramNotFound("[CancellableShellProcess]", launch.Executable, program);
        result.startError = program.Error;
        return result;
    }

    ChildPipe stdinPipe;
    ChildPipe stdoutPipe;
    ChildPipe stderrPipe;
    if (!stdinPipe.Create(/*parentReads=*/false) || !stdoutPipe.Create(true) || !stderrPipe.Create(true))
    {
        Logger::Log::Error("[CancellableShellProcess] CreatePipe failed (err={})", ::GetLastError());
        stdinPipe.Close();
        stdoutPipe.Close();
        stderrPipe.Close();
        return result;
    }

    std::wstring commandLine = Platform::QuoteWindowsArgument(program.Program.wstring());
    for (const std::string& arg : launch.Arguments)
    {
        commandLine.push_back(L' ');
        commandLine += Platform::QuoteWindowsArgument(Platform::Utf8ToWide(arg));
    }
    // A joined stderr is the stdout pipe, so the child does not hold the stderr pipe's write end.
    Platform::ProgramStart start;
    start.CommandLine = std::move(commandLine);
    start.EnvironmentBlock = std::move(*environmentBlock);
    start.WorkingDirectory = launch.WorkingDirectory.wstring();
    start.Stdin = stdinPipe.Read;
    start.Stdout = stdoutPipe.Write;
    start.Stderr = launch.StderrJoinsStdout ? stdoutPipe.Write : stderrPipe.Write;
    start.CreationFlags = CREATE_NO_WINDOW | (launch.CancelEndsProcessTree ? CREATE_SUSPENDED : 0u);
    PROCESS_INFORMATION pi{};
    const bool created = Platform::StartProgram(std::move(start), pi);
    // The child holds its own copies; close ours so reads end when the child exits.
    ChildPipe::CloseEnd(stdinPipe.Read);
    ChildPipe::CloseEnd(stdoutPipe.Write);
    ChildPipe::CloseEnd(stderrPipe.Write);

    if (!created)
    {
        Logger::Log::Error("[CancellableShellProcess] CreateProcess failed for {} (err={})",
                           launch.Executable, ::GetLastError());
        stdinPipe.Close();
        stdoutPipe.Close();
        stderrPipe.Close();
        return result;
    }

    {
        std::lock_guard<std::mutex> lock(m_HandleMutex);
        m_ProcessHandle = pi.hProcess;
        if (launch.CancelEndsProcessTree)
        {
            m_ProcessTree = std::make_unique<Platform::ProcessTree>();
            if (!m_ProcessTree->Hold(pi.hProcess))
                Logger::Log::Warning("[CancellableShellProcess] the system does not hold the programs that {} starts "
                                     "(err={}): a cancel ends {} alone",
                                     launch.Executable, ::GetLastError(), launch.Executable);
        }
        if (m_KillRequested.load())
        {
            result.cancelled = true;
            TerminateChildLocked();  // Kill() raced ahead of process creation
        }
        else if (launch.CancelEndsProcessTree && ::ResumeThread(pi.hThread) == static_cast<DWORD>(-1))
        {
            const DWORD error = ::GetLastError();
            result.startError = "Windows did not let '" + launch.Executable + "' run (error " + std::to_string(error) +
                                "). Try again. If it fails again, look for a security program that stops it.";
            Logger::Log::Error("[CancellableShellProcess] {}", result.startError);
            TerminateChildLocked();
        }
    }
    ::CloseHandle(pi.hThread);

    // A thread of its own writes the payload, so a child that writes before it reads all of its input cannot deadlock
    // the run. Not a pool thread: anonymous pipes have no overlapped write, so the stop below uses CancelSynchronousIo,
    // which cancels any synchronous I/O of the thread it names. With no payload, closing the write end ends the input.
    std::atomic<bool> childGone{false};
    std::optional<std::thread> stdinWriter;
    if (launch.StdinPayload.empty())
    {
        ChildPipe::CloseEnd(stdinPipe.Write);
    }
    else
    {
        stdinWriter.emplace(WriteStdin, stdinPipe.Write, std::cref(launch.StdinPayload), std::cref(childGone));
        ++m_ThreadStarts;
        stdinPipe.Write = nullptr;  // owned and closed by the writer
    }

    CappedLineSink sink{ result.overlongStdoutLines, onLine };
    bool stdoutOpen = true;
    bool stderrOpen = true;
    bool exited = false;
    char buf[4096];
    for (;;)
    {
        if (!result.cancelled && ((shouldCancel && shouldCancel()) || m_KillRequested.load()))
        {
            result.cancelled = true;
            std::lock_guard<std::mutex> lock(m_HandleMutex);
            TerminateChildLocked();
        }

        const std::size_t outBytes = ReadAvailable(stdoutPipe.Read, stdoutOpen, buf, sizeof(buf));
        sink.Consume(buf, outBytes);
        const std::size_t errBytes = ReadAvailable(stderrPipe.Read, stderrOpen, buf, sizeof(buf));
        AppendToTail(result.stderrTail, buf, errBytes);
        if (outBytes > 0 || errBytes > 0)
            continue;
        if (!stdoutOpen && !stderrOpen)
            break;  // both write ends closed and drained
        if (exited)
            break;  // drained everything after exit
        if (::WaitForSingleObject(pi.hProcess, kPollMs) == WAIT_OBJECT_0)
            exited = true;  // loop once more to drain any final bytes
    }
    sink.Flush();
    TrimTail(result.stderrTail);

    ::WaitForSingleObject(pi.hProcess, INFINITE);
    // A write still pending now is held by another process with the read end (a
    // descendant of the child, or a process another thread started with
    // CreateProcess(TRUE)): cancel it rather than wait on that process.
    childGone.store(true);
    if (stdinWriter)
    {
        while (::WaitForSingleObject(stdinWriter->native_handle(), kPollMs) == WAIT_TIMEOUT)
            ::CancelSynchronousIo(stdinWriter->native_handle());
        stdinWriter->join();
    }
    DWORD exitCode = 0;
    ::GetExitCodeProcess(pi.hProcess, &exitCode);
    result.exitCode = result.startError.empty() ? static_cast<int>(exitCode) : ShellProcessResult::kNotStarted;

    std::unique_ptr<Platform::ProcessTree> tree;
    {
        std::lock_guard<std::mutex> lock(m_HandleMutex);
        result.cancelled = result.cancelled || m_KillRequested.load();
        m_ProcessHandle = nullptr;
        tree = std::move(m_ProcessTree);
    }
    if (tree)
        FinishProcessTree(*tree, result.cancelled, launch.Executable);
    ::CloseHandle(pi.hProcess);
    stdoutPipe.Close();
    stderrPipe.Close();
    return result;
}

#else  // POSIX

namespace {
// The exit code of a RunProcessCaptured whose program PATH does not hold or that does not start, as of a shell.
constexpr int kProgramNotStartedExitCode = 127;

// The most bytes that one read() of a child's output takes.
constexpr std::size_t kReadChunkBytes = 4096;

// How often a run looks whether a child with closed output has ended.
constexpr int kExitPollMs = 1;

// True when `child` has ended. Nobody else gets its id, because this call does not reap it.
bool HasEnded(pid_t child)
{
    siginfo_t info{};
    return ::waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOWAIT | WNOHANG) != 0 || info.si_pid == child;
}

// Tells a run when it may return after its cancel.
class CancelWait
{
public:
    // A run that ends its process tree is over when no process of the tree runs; after kCancelWait they get SIGKILL.
    // Another run is over when its output is closed, or after kCancelWait. Ask it until it is true, from the cancel on.
    bool IsOver(pid_t child, bool endsProcessTree, bool isOutputOpen)
    {
        const auto now = std::chrono::steady_clock::now();
        if (!m_Start)
            m_Start = now;
        const bool isLate = now - *m_Start >= kCancelWait;
        if (!endsProcessTree)
            return isLate || !isOutputOpen;
        const std::size_t running = Platform::SignalSession(child, isLate ? SIGKILL : 0);
        if (running == 0)
            return true;
        if (now - *m_Start < 2 * kCancelWait)
            return false;
        // The kernel holds the process, or it belongs to another user.
        Logger::Log::Warning("[CancellableShellProcess] {} process(es) of a canceled command do not end", running);
        return true;
    }

private:
    std::optional<std::chrono::steady_clock::time_point> m_Start;
};
} // namespace

ShellProcessResult RunProcessCaptured(const std::string& executable,
                                      const std::vector<std::string>& arguments,
                                      std::chrono::milliseconds timeout)
{
    ShellProcessResult result;
    int fds[2];
    if (!Platform::CreateProgramPipe(fds))
    {
        Logger::Log::Error("[RunProcessCaptured] pipe() failed (errno={})", errno);
        return result;
    }
    const int readFd = fds[0];
    const int writeFd = fds[1];

    Platform::ProgramStart start{.Program = FindProgramToExecute(executable, {}).Program.native(),
                                 .Arguments = {executable},
                                 .Environment = Platform::BuildChildEnvironment({}).value(),
                                 .Stdout = writeFd,
                                 .Stderr = writeFd};
    start.Arguments.insert(start.Arguments.end(), arguments.begin(), arguments.end());
    const Platform::StartedProgram child = Platform::StartProgram(start);
    ::close(writeFd);
    if (child.Error != 0)
    {
        if (!start.Program.empty())
            Logger::Log::Error("[RunProcessCaptured] could not start {} (errno={})", start.Program, child.Error);
        ::close(readFd);
        result.exitCode = kProgramNotStartedExitCode;
        return result;
    }
    const pid_t pid = child.Id;

    const bool useTimeout = timeout > std::chrono::milliseconds::zero();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool timedOut = false;

    char buffer[kReadChunkBytes];
    pollfd pfd{};
    pfd.fd = readFd;
    pfd.events = POLLIN;
    for (;;)
    {
        int waitMs = -1;
        if (useTimeout)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                timedOut = true;
                break;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            waitMs = remaining > std::numeric_limits<int>::max()
                         ? std::numeric_limits<int>::max()
                         : static_cast<int>(remaining);
        }

        const int ready = ::poll(&pfd, 1, waitMs);
        if (ready < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (ready == 0)
        {
            timedOut = true;
            break;
        }

        const ssize_t got = ::read(readFd, buffer, sizeof(buffer));
        if (got > 0)
        {
            result.output.append(buffer, buffer + got);
            continue;
        }
        if (got == 0)
            break;  // EOF: child closed its output
        if (errno == EINTR)
            continue;
        break;
    }
    ::close(readFd);

    if (timedOut)
    {
        ::kill(pid, SIGKILL);
        result.cancelled = true;
    }

    int status = 0;
    pid_t reaped = 0;
    do { reaped = ::waitpid(pid, &status, 0); } while (reaped < 0 && errno == EINTR);
    if (reaped == pid)
    {
        if (WIFEXITED(status))
            result.exitCode = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            result.exitCode = 128 + WTERMSIG(status);
    }

    return result;
}

void CancellableShellProcess::TerminateChildLocked()
{
    if (m_Pid <= 0)
        return;
    if (m_CancelEndsProcessTree)
        Platform::SignalProcessGroup(m_Pid, SIGTERM); // Run() waits for the end of the tree
    else
        ::kill(m_Pid, SIGKILL);
}

int CancellableShellProcess::ReapChildLocked()
{
    int status = 0;
    pid_t reaped = 0;
    do { reaped = ::waitpid(m_Pid, &status, 0); } while (reaped < 0 && errno == EINTR);
    m_Pid = -1;
    if (reaped < 0)
        return ShellProcessResult::kNotStarted;
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}

// The shell is a launch as any other, so its cancel ends the tree.
ShellProcessResult CancellableShellProcess::Run(const std::string& command,
                                                const std::filesystem::path& workingDirectory,
                                                std::function<bool()> shouldCancel,
                                                std::function<void(const std::string& line)> onLine)
{
    const ProcessLaunch shell{.Executable = "/bin/sh",
                              .Arguments = {"-c", command},
                              .WorkingDirectory = workingDirectory,
                              .StderrJoinsStdout = true,
                              .CancelEndsProcessTree = true};
    std::string output;
    ShellProcessResult result = Run(shell, std::move(shouldCancel), [&output, &onLine](const std::string& line) {
        output += line;
        output += '\n';
        if (onLine)
            onLine(line);
    });
    result.output = std::move(output);
    return result;
}

namespace {
void CloseFd(int& fd)
{
    if (fd >= 0)
        ::close(fd);
    fd = -1;
}

// Makes the parent's end of the child's stdin ready for the poll loop: a write never
// blocks, and where the system has F_SETNOSIGPIPE a write with no reader raises no
// SIGPIPE. Returns false when a setting failed.
bool PrepareStdinWriteEnd(int fd)
{
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
        return false;
#if defined(F_SETNOSIGPIPE)
    return ::fcntl(fd, F_SETNOSIGPIPE, 1) == 0;
#else
    return true;
#endif
}

// One write that cannot end this process with SIGPIPE. Without F_SETNOSIGPIPE the signal
// is blocked on this thread for the write, and a SIGPIPE that the write raised is taken
// before the mask is restored: the system sends it to the thread that wrote.
ssize_t WriteWithoutPipeSignal(int fd, const char* data, std::size_t count)
{
#if defined(F_SETNOSIGPIPE)
    return ::write(fd, data, count);
#else
    sigset_t pipeSignal;
    sigemptyset(&pipeSignal);
    sigaddset(&pipeSignal, SIGPIPE);
    sigset_t previousMask;
    ::pthread_sigmask(SIG_BLOCK, &pipeSignal, &previousMask);
    sigset_t pending;
    sigpending(&pending);
    const bool wasPending = sigismember(&pending, SIGPIPE) == 1;
    const ssize_t written = ::write(fd, data, count);
    const int writeError = errno;
    if (written < 0 && writeError == EPIPE && !wasPending)
    {
        sigpending(&pending);
        int taken = 0;
        if (sigismember(&pending, SIGPIPE) == 1)
            sigwait(&pipeSignal, &taken);
    }
    ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    errno = writeError;
    return written;
#endif
}

// One write of the payload from `offset` once poll() reported the write end. Closes `fd`
// after the last byte, which gives the child its end of input, and after a failed write
// (a broken pipe: nothing reads the child's stdin any more).
void WriteReady(int& fd, short revents, const std::string& payload, std::size_t& offset)
{
    if (fd < 0 || !(revents & (POLLOUT | POLLERR | POLLHUP)))
        return;
    const std::size_t count = std::min(payload.size() - offset, kStdinChunkBytes);
    const ssize_t written = WriteWithoutPipeSignal(fd, payload.data() + offset, count);
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
    if (written > 0)
        offset += static_cast<std::size_t>(written);
    if (written <= 0 || offset == payload.size())
        CloseFd(fd);
}

// One read from `fd` once poll() reported it. Clears `open` at end of file or on
// an error. Returns the bytes read.
std::size_t ReadReady(int fd, short revents, bool& open, char* buffer, std::size_t capacity)
{
    if (!open || !(revents & (POLLIN | POLLHUP | POLLERR)))
        return 0;
    const ssize_t got = ::read(fd, buffer, capacity);
    if (got > 0)
        return static_cast<std::size_t>(got);
    if (got < 0 && errno == EINTR)
        return 0;
    open = false;
    return 0;
}
} // namespace

ShellProcessResult CancellableShellProcess::Run(const ProcessLaunch& launch,
                                                std::function<bool()> shouldCancel,
                                                std::function<void(const std::string& line)> onLine)
{
    ShellProcessResult result;
    m_KillRequested.store(false);
    std::optional<std::vector<std::string>> environmentEntries = Platform::BuildChildEnvironment(launch.Environment);
    if (!environmentEntries)
    {
        Logger::Log::Error("[CancellableShellProcess] an environment edit's name is empty or contains '='; {} not started",
                           launch.Executable);
        return result;
    }
    const ProgramToExecute program = FindProgramToExecute(launch.Executable, launch.Environment);
    if (program.Program.empty())
    {
        LogProgramNotFound("[CancellableShellProcess]", launch.Executable, program);
        return result;
    }

    int stdinFds[2] = {-1, -1};
    int stdoutFds[2] = {-1, -1};
    int stderrFds[2] = {-1, -1};
    if (!Platform::CreateProgramPipe(stdinFds) || !Platform::CreateProgramPipe(stdoutFds) ||
        !Platform::CreateProgramPipe(stderrFds))
    {
        Logger::Log::Error("[CancellableShellProcess] pipe() failed (errno={})", errno);
        for (int* fd : {&stdinFds[0], &stdinFds[1], &stdoutFds[0], &stdoutFds[1], &stderrFds[0], &stderrFds[1]})
            CloseFd(*fd);
        return result;
    }

    Platform::ProgramStart start{.Program = program.Program.native(),
                                 .Arguments = {launch.Executable},
                                 .Environment = std::move(*environmentEntries),
                                 .WorkingDirectory = launch.WorkingDirectory.string(),
                                 .Stdin = stdinFds[0],
                                 .Stdout = stdoutFds[1],
                                 .Stderr = launch.StderrJoinsStdout ? stdoutFds[1] : stderrFds[1],
                                 .Group = launch.CancelEndsProcessTree ? Platform::ProgramGroup::OwnSession
                                                                       : Platform::ProgramGroup::Inherited};
    start.Arguments.insert(start.Arguments.end(), launch.Arguments.begin(), launch.Arguments.end());
    const Platform::StartedProgram child = Platform::StartProgram(start);
    CloseFd(stdinFds[0]);
    CloseFd(stdoutFds[1]);
    CloseFd(stderrFds[1]);
    if (child.Error != 0)
    {
        Logger::Log::Error("[CancellableShellProcess] could not start {} in '{}' (errno={})", launch.Executable,
                           start.WorkingDirectory, child.Error);
        for (int* fd : {&stdinFds[1], &stdoutFds[0], &stderrFds[0]})
            CloseFd(*fd);
        return result;
    }
    const pid_t pid = child.Id;
    {
        std::lock_guard<std::mutex> lock(m_HandleMutex);
        m_Pid = pid;
        m_CancelEndsProcessTree = launch.CancelEndsProcessTree;
        if (m_KillRequested.load())
        {
            result.cancelled = true;
            TerminateChildLocked();
        }
    }

    // The poll loop writes the payload with the write end in its poll set, so a child that
    // writes before it has read all of its input cannot deadlock against a parent blocked
    // on a full stdin pipe. With no payload, closing the write end gives the end of input.
    std::size_t stdinOffset = 0;
    if (launch.StdinPayload.empty())
    {
        CloseFd(stdinFds[1]);
    }
    else if (!PrepareStdinWriteEnd(stdinFds[1]))
    {
        Logger::Log::Error("[CancellableShellProcess] could not make the stdin pipe of {} non-blocking (errno={}); "
                           "its stdin payload is not written",
                           launch.Executable, errno);
        CloseFd(stdinFds[1]);
    }

    CappedLineSink sink{ result.overlongStdoutLines, onLine };
    bool stdoutOpen = true;
    bool stderrOpen = true;
    char buffer[kReadChunkBytes];
    CancelWait cancelWait;
    try
    {
        for (;;)
        {
            if (!result.cancelled && ((shouldCancel && shouldCancel()) || m_KillRequested.load()))
            {
                result.cancelled = true;
                std::lock_guard<std::mutex> lock(m_HandleMutex);
                TerminateChildLocked();
                CloseFd(stdinFds[1]);  // a killed child reads no more
            }
            // With its output closed the child gets its payload until it exits, also when a
            // descendant holds its stdin and never reads.
            const bool isOutputOpen = stdoutOpen || stderrOpen;
            if (result.cancelled ? cancelWait.IsOver(pid, launch.CancelEndsProcessTree, isOutputOpen)
                                 : !isOutputOpen && HasEnded(pid))
                break;

            pollfd fds[3] = {{stdoutOpen ? stdoutFds[0] : -1, POLLIN, 0},
                             {stderrOpen ? stderrFds[0] : -1, POLLIN, 0},
                             {stdinFds[1], POLLOUT, 0}};
            const int ready = ::poll(fds, 3, isOutputOpen ? kPollMs : kExitPollMs);
            if (ready < 0 && errno != EINTR)
            {
                stdoutOpen = stderrOpen = false;  // unreadable; the child can still end or be canceled
                CloseFd(stdinFds[1]);
            }
            if (ready <= 0)
                continue;  // cancellation re-checked at the top
            sink.Consume(buffer, ReadReady(stdoutFds[0], fds[0].revents, stdoutOpen, buffer, sizeof(buffer)));
            AppendToTail(result.stderrTail, buffer, ReadReady(stderrFds[0], fds[1].revents, stderrOpen, buffer, sizeof(buffer)));
            WriteReady(stdinFds[1], fds[2].revents, launch.StdinPayload, stdinOffset);
        }
        sink.Flush();
    }
    catch (...)
    {
        // A callback threw: end the child and close its pipes before the exception leaves.
        {
            std::lock_guard<std::mutex> lock(m_HandleMutex);
            TerminateChildLocked();
            if (launch.CancelEndsProcessTree)
                Platform::SignalSession(m_Pid, SIGKILL);
            ReapChildLocked();
        }
        for (int* fd : {&stdinFds[1], &stdoutFds[0], &stderrFds[0]})
            CloseFd(*fd);
        throw;
    }
    CloseFd(stdinFds[1]);  // still open when the child ended before it had read all of its input
    TrimTail(result.stderrTail);
    {
        std::lock_guard<std::mutex> lock(m_HandleMutex);
        result.exitCode = ReapChildLocked();
        result.cancelled = result.cancelled || m_KillRequested.load();
    }
    CloseFd(stdoutFds[0]);
    CloseFd(stderrFds[0]);
    return result;
}

#endif

#if !defined(_WIN32)
namespace {
/// The folders a Finder-launched Editor's PATH lacks, in search order.
constexpr const char* kPackageManagerFolders[] = {"/opt/homebrew/bin", "/usr/local/bin", "/usr/bin", "/bin"};
} // namespace

std::string PathWithPackageManagerFolders()
{
    const char* inherited = std::getenv("PATH");
    // An empty entry is the current folder for a shell, so an empty inherited PATH adds no separator.
    std::string path = Join(kPackageManagerFolders, ":");
    if (inherited && *inherited)
        path.append(":").append(inherited);
    return path;
}
#endif

PythonExecutableSearch FindPythonExecutable()
{
    if (const char* configured = std::getenv("GE_PYTHON"); configured && *configured)
    {
        // The user sets GE_PYTHON on purpose, so a value that is not a file is an error, not a skip to PATH. A relative
        // value would name a file of the current folder, the root of the open project.
        const std::filesystem::path configuredPath(configured);
        if (!configuredPath.is_absolute())
            return {{}, "GE_PYTHON names " + PathToUtf8(configuredPath) +
                            ", which is a relative path: set it to the full path of the interpreter, or unset it."};
        std::error_code chosenError;
        if (std::filesystem::is_regular_file(configuredPath, chosenError))
            return {configuredPath, {}};
        return {{}, "GE_PYTHON names " + PathToUtf8(configuredPath) + ", which is not a file: correct it or unset it."};
    }

#if defined(_WIN32)
    const char* names[] = {"python.exe", "python3.exe"};
#else
    const char* names[] = {"python3", "python"};
#endif

    std::vector<std::filesystem::path> folders;
#if defined(__APPLE__)
    // A bundled Editor launched from Finder inherits a minimal PATH, so the
    // usual package-manager prefixes are searched explicitly.
    folders.emplace_back("/opt/homebrew/bin");
    folders.emplace_back("/usr/local/bin");
    folders.emplace_back("/usr/bin");
#endif
    const std::vector<std::filesystem::path> pathFolders = Platform::PathFolders({});
    folders.insert(folders.end(), pathFolders.begin(), pathFolders.end());

    // A Windows app execution alias opens the Microsoft Store in place of Python, so only a native program is taken.
    for (const char* name : names)
    {
        for (const Platform::FoundProgram& found : Platform::FindPrograms(name, folders))
        {
            if (found.Kind == Platform::FoundProgramKind::Executable)
                return {found.Path, {}};
        }
    }
    return {{}, "No Python 3 interpreter found on PATH: install Python 3 (python.org on Windows, brew install "
                "python on macOS) or set GE_PYTHON to its path."};
}

} // namespace GameEngine
