#include "VCSIntegration/VCSCommandExecutor.h"
#include "VCSIntegration/VCSOperationHelpers.h"

#include "ScopedActivePollStopFlag.h"
#include "ScopedRemoteCommandScope.h"

#include "Logger/Logger.h"
#include "Platform/Capabilities.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include "Platform/ProcessTree.h"
#include "Platform/WideText.h"
#include "Types/FlatSet.h"

#include <mutex>
#include <windows.h>
#else
#include "Platform/ProgramStart.h"

#include <cerrno>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#endif

namespace GameEngine
{
namespace
{

using Result = VCSCommandExecutor::Result;
using Environment = VCSCommandExecutor::Environment;
using StopReason = VCSCommandExecutor::StopReason;
using Clock = std::chrono::steady_clock;

// The overrides as environment edits, each setting its variable.
std::vector<Platform::EnvironmentEdit> ToEnvironmentEdits(const Environment& overrides)
{
    std::vector<Platform::EnvironmentEdit> edits;
    edits.reserve(overrides.size());
    for (const auto& [name, value] : overrides)
        edits.push_back({name, value});
    return edits;
}

constexpr const char* kInvalidEnvironmentName = "An environment variable name is empty or contains '='";
constexpr const char* kCancelledError = "Version control command was cancelled";
constexpr std::chrono::milliseconds kPostExitDrainGrace{500};

struct CancelFlags
{
    const std::atomic<bool>* Caller = nullptr;
    const std::atomic<bool>* ActivePoll = nullptr;
    const std::atomic<bool>* ActiveRemote = nullptr;

    bool IsCancelled() const noexcept
    {
        return (Caller != nullptr && Caller->load(std::memory_order_acquire)) ||
               (ActivePoll != nullptr && ActivePoll->load(std::memory_order_acquire)) ||
               (ActiveRemote != nullptr && ActiveRemote->load(std::memory_order_acquire));
    }
};

std::optional<std::chrono::milliseconds> EffectiveTimeout(
    std::optional<std::chrono::milliseconds> timeout) noexcept
{
    if (!timeout || *timeout <= std::chrono::milliseconds::zero())
        return std::nullopt;
    return timeout;
}

std::string FormatCommandLabel(const std::filesystem::path& executable,
                               const std::vector<std::string>& args)
{
    std::string label = PathToUtf8(executable.stem());
    if (label.empty())
        label = PathToUtf8(executable.filename());
    if (label.empty())
        label = PathToUtf8(executable);

    // Prefer the first non-option argument so leading global flags such as
    // --no-optional-locks or --no-pager do not obscure the subcommand.
    std::string_view subcommand;
    for (const std::string& arg : args)
    {
        if (!arg.empty() && arg.front() != '-')
        {
            subcommand = arg;
            break;
        }
    }
    if (subcommand.empty() && !args.empty() && !args.front().empty())
        subcommand = args.front();

    if (!subcommand.empty())
    {
        label.push_back(' ');
        label.append(subcommand);
    }
    return label;
}

std::string BuildStopErrorMessage(const std::string& capturedError,
                                  StopReason reason,
                                  std::string_view commandLabel,
                                  std::optional<std::chrono::milliseconds> timeout)
{
    std::string suffix;
    if (reason == StopReason::Cancelled)
    {
        suffix = kCancelledError;
    }
    else
    {
        const std::string duration = timeout ? VCS::FormatTimeoutDuration(*timeout) : std::string("0 ms");
        suffix = "'" + std::string(commandLabel) + "' did not finish in " + duration +
                 " and was stopped. The status shown can be out of date. Run the command in a terminal to see what "
                 "it waits for.";
    }
    if (capturedError.empty())
        return suffix;
    return capturedError + "\n" + suffix;
}

Result MakeCancelledResult()
{
    Result result;
    result.success = false;
    result.stopReason = StopReason::Cancelled;
    result.exitCode = -1;
    result.error = kCancelledError;
    return result;
}

#ifdef _WIN32
// The CreateProcessW command line: the quoted executable, then the arguments.
using ProcessCommand = std::wstring;

ProcessCommand BuildCommandLine(const std::filesystem::path& executable, const std::wstring& arguments)
{
    return std::wstring(L"\"") + executable.wstring() + L"\" " + arguments;
}

// Each argument is decoded from UTF-8 to UTF-16, then quoted for CommandLineToArgvW. The arguments are joined by
// spaces.
std::wstring JoinQuotedArguments(const std::vector<std::string>& args)
{
    std::wstring joined;
    for (const auto& argument : args)
    {
        if (!joined.empty())
            joined += L" ";
        joined += Platform::QuoteWindowsArgument(Platform::Utf8ToWide(argument));
    }
    return joined;
}

// The fix that a refused start states: the version control settings name the tool.
constexpr std::string_view kSetTheToolPath =
    "Set the full path of the tool's native .exe in the version control settings, or set only its file name there and "
    "put its folder on PATH.";

// The program that a start runs for an executable, or the cause and the fix when it runs none.
struct ProgramToStart
{
    std::filesystem::path Program; // empty when nothing starts
    std::string Error;             // the cause and the fix of a refusal; else empty
};

ProgramToStart RefuseStart(const std::filesystem::path& executable, std::string_view cause)
{
    return {{}, "Could not start '" + PathToUtf8(executable) + "': " + std::string(cause) + ". " +
                    std::string(kSetTheToolPath)};
}

// A name without a folder is the first native program in a PATH folder, never one in the current folder. A full path
// starts only the native program or the app alias that it names (Platform::ClassifyGivenProgram); every other given
// path starts nothing.
ProgramToStart FindProgramToStart(const std::filesystem::path& executable)
{
    if (executable.empty())
        return {};
    Platform::GivenProgram given = Platform::ClassifyGivenProgram(executable);
    if (given.Kind == Platform::GivenProgramKind::Executable ||
        given.Kind == Platform::GivenProgramKind::AppExecutionAlias)
        return {std::move(given.Path), {}};
    if (given.Kind != Platform::GivenProgramKind::RelativePath || executable.has_parent_path())
        return RefuseStart(executable, Platform::GivenProgramRefusal(given.Kind));
    if (std::filesystem::path found = Platform::FindNativeProgramOnPath(PathToUtf8(executable)); !found.empty())
        return {std::move(found), {}};
    return RefuseStart(executable, "no native program of that name is in a PATH folder");
}

// The values whose refusal this process logged. The status polls call Execute on their own threads.
std::mutex s_LoggedRefusalsMutex;
FlatSet<std::string> s_LoggedRefusals; // guarded by s_LoggedRefusalsMutex

// Logs the refusal of `executable` the first time this process refuses that value: the status polls try the same
// setting again on every poll.
void WarnOnceAboutRefusal(const std::filesystem::path& executable, const std::string& error)
{
    {
        const std::lock_guard<std::mutex> lock(s_LoggedRefusalsMutex);
        if (!s_LoggedRefusals.Insert(PathToUtf8(executable)))
            return;
    }
    Logger::Log::Warning("VCS: {}", error);
}

// What the child can write before it waits for this process, which looks into the pipe once per poll interval. The
// system's default of 4 KB makes a child with a large output (a big scene at HEAD) wait thousands of times.
constexpr DWORD kPipeCapacity = 1024 * 1024;
constexpr DWORD kPipePollIntervalMs = 10;
constexpr DWORD kTerminateWaitMs = 5000;

class ScopedHandle
{
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) noexcept : m_Handle(handle) {}
    ~ScopedHandle() noexcept { Reset(); }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    HANDLE Get() const noexcept { return m_Handle; }
    HANDLE* Put() noexcept
    {
        Reset();
        return &m_Handle;
    }

    void Reset() noexcept
    {
        if (m_Handle != nullptr && m_Handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(m_Handle);
        m_Handle = nullptr;
    }

private:
    HANDLE m_Handle = nullptr;
};

// One anonymous pipe between this process and the child. Both ends start
// non-inheritable and only the child's write end is marked inheritable.
struct WindowsChildPipe
{
    ScopedHandle Read;
    ScopedHandle Write;

    bool Create()
    {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;
        if (!::CreatePipe(Read.Put(), Write.Put(), &sa, kPipeCapacity))
            return false;
        if (!::SetHandleInformation(Write.Get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
        {
            Close();
            return false;
        }
        return true;
    }

    void Close() noexcept
    {
        Read.Reset();
        Write.Reset();
    }
};

// Appends what the pipe holds right now to sink without blocking. Returns
// false when the pipe is empty or closed.
bool ReadAvailable(HANDLE pipe, std::string& sink)
{
    if (pipe == nullptr)
        return false;
    DWORD available = 0;
    if (!::PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || available == 0)
        return false;

    const size_t start = sink.size();
    sink.resize(start + available);
    DWORD bytesRead = 0;
    if (!::ReadFile(pipe, sink.data() + start, available, &bytesRead, nullptr))
        bytesRead = 0;
    sink.resize(start + bytesRead);
    return bytesRead > 0;
}

// Returns true when either pipe produced data.
bool ReadAvailablePipes(HANDLE outPipe, HANDLE errPipe, std::string& output, std::string& errorOutput)
{
    const bool readOutput = ReadAvailable(outPipe, output);
    const bool readError = ReadAvailable(errPipe, errorOutput);
    return readOutput || readError;
}

// Ends `process` and, when `tree` holds it, all that it started.
void TerminateWindowsProcessTree(Platform::ProcessTree& tree, HANDLE process)
{
    tree.Terminate();
    ::TerminateProcess(process, 1);
}

#else
// The program's argv; the first entry is the program that runs.
using ProcessCommand = std::vector<std::string>;

constexpr size_t kPipeReadBufferSize = 4096;
constexpr int kPipePollIntervalMs = 10;

class ScopedFd
{
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) noexcept : m_Fd(fd) {}
    ~ScopedFd() noexcept { Reset(); }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& other) noexcept : m_Fd(std::exchange(other.m_Fd, -1)) {}
    ScopedFd& operator=(ScopedFd&& other) noexcept
    {
        if (this != &other)
            Reset(std::exchange(other.m_Fd, -1));
        return *this;
    }

    int Get() const noexcept { return m_Fd; }
    bool IsValid() const noexcept { return m_Fd >= 0; }

    void Reset(int replacement = -1) noexcept
    {
        if (m_Fd >= 0)
            ::close(m_Fd);
        m_Fd = replacement;
    }

private:
    int m_Fd = -1;
};

struct PosixPipe
{
    ScopedFd Read;
    ScopedFd Write;

    bool Create()
    {
        int fds[2] = {-1, -1};
        if (!Platform::CreateProgramPipe(fds))
            return false;
        Read.Reset(fds[0]);
        Write.Reset(fds[1]);
        return true;
    }
};

// Appends one read of fd to sink. Clears open at end of file or on error.
bool ReadInto(int fd, bool& open, std::string& sink)
{
    char buffer[kPipeReadBufferSize];
    ssize_t bytesRead = 0;
    do
    {
        bytesRead = ::read(fd, buffer, sizeof(buffer));
    } while (bytesRead < 0 && errno == EINTR);
    if (bytesRead > 0)
    {
        sink.append(buffer, static_cast<size_t>(bytesRead));
        return true;
    }
    open = false;
    return false;
}

// Waits up to timeoutMs for either open pipe to become readable and reads what
// arrived. Returns true when either pipe produced data. poll(), not select():
// select() is undefined for descriptors at or above FD_SETSIZE, which a
// long-running editor process can reach.
bool ReadAvailablePipes(int outFd, bool& outOpen, int errFd, bool& errOpen,
                        std::string& output, std::string& errorOutput, int timeoutMs)
{
    pollfd fds[2] = {
        {outOpen ? outFd : -1, POLLIN, 0},
        {errOpen ? errFd : -1, POLLIN, 0},
    };
    int ready = 0;
    do
    {
        ready = ::poll(fds, 2, timeoutMs);
    } while (ready < 0 && errno == EINTR && timeoutMs == 0);
    if (ready <= 0)
        return false;

    bool readAny = false;
    if (outOpen)
    {
        if (fds[0].revents & POLLNVAL)
            outOpen = false;
        else if (fds[0].revents & (POLLIN | POLLHUP | POLLERR))
            readAny = ReadInto(outFd, outOpen, output) || readAny;
    }
    if (errOpen)
    {
        if (fds[1].revents & POLLNVAL)
            errOpen = false;
        else if (fds[1].revents & (POLLIN | POLLHUP | POLLERR))
            readAny = ReadInto(errFd, errOpen, errorOutput) || readAny;
    }
    return readAny;
}

void ReapPosixChild(pid_t pid, int& status) noexcept
{
    pid_t reaped = 0;
    do
    {
        reaped = ::waitpid(pid, &status, 0);
    } while (reaped < 0 && errno == EINTR);
}

#endif

Result RunProcess(const std::filesystem::path& executable,
                  const std::filesystem::path& workingDir,
                  const ProcessCommand& command,
                  std::string_view commandLabel,
                  bool captureOutput,
                  const Environment& environment,
                  std::optional<std::chrono::milliseconds> effectiveTimeout,
                  const CancelFlags& cancelFlags);

} // namespace

VCSCommandExecutor::Result VCSCommandExecutor::Execute(
    const std::filesystem::path& executable,
    const std::filesystem::path& workingDir,
    const std::vector<std::string>& args,
    bool captureOutput,
    const Environment& environment,
    std::optional<std::chrono::milliseconds> timeout,
    const std::atomic<bool>* cancelFlag)
{
    const CancelFlags cancelFlags{
        cancelFlag,
        ScopedActivePollStopFlag::Current(),
        ScopedRemoteCommandScope::CurrentCancelFlag(),
    };
    if (cancelFlags.IsCancelled())
    {
        ScopedRemoteCommandScope::RecordStop(StopReason::Cancelled, std::nullopt);
        return MakeCancelledResult();
    }

    std::optional<std::chrono::milliseconds> effectiveTimeout = EffectiveTimeout(timeout);
    if (!effectiveTimeout)
        effectiveTimeout = EffectiveTimeout(ScopedRemoteCommandScope::CurrentDefaultTimeout());
    const std::string commandLabel = FormatCommandLabel(executable, args);

    // A command line, and each argv entry, ends at its first NUL byte, so such an argument cannot reach the child whole.
    for (std::size_t index = 0; index < args.size(); ++index)
    {
        if (args[index].find('\0') == std::string::npos)
            continue;
        Result refused;
        refused.error = "'" + commandLabel + "' did not start: argument " + std::to_string(index + 1) +
                        " holds a NUL byte, which a command line cannot carry. Remove the byte from the argument.";
        return refused;
    }

    Result result;
#ifdef _WIN32
    ProgramToStart program = FindProgramToStart(executable);
    if (!program.Error.empty())
    {
        WarnOnceAboutRefusal(executable, program.Error);
        Result refused;
        refused.error = std::move(program.Error);
        return refused;
    }
    result = RunProcess(program.Program, workingDir, BuildCommandLine(program.Program, JoinQuotedArguments(args)),
                        commandLabel, captureOutput, environment, effectiveTimeout, cancelFlags);
#else
    ProcessCommand argv;
    argv.reserve(args.size() + 1);
    argv.push_back(executable.string());
    argv.insert(argv.end(), args.begin(), args.end());
    result = RunProcess(executable, workingDir, argv, commandLabel, captureOutput, environment, effectiveTimeout,
                        cancelFlags);
#endif
    if (result.stopReason != StopReason::None)
    {
        ScopedRemoteCommandScope::RecordStop(
            result.stopReason,
            result.stopReason == StopReason::TimedOut ? effectiveTimeout : std::nullopt);
    }
    return result;
}

namespace
{

Result RunProcess(const std::filesystem::path& executable,
                  const std::filesystem::path& workingDir,
                  const ProcessCommand& command,
                  std::string_view commandLabel,
                  bool captureOutput,
                  const Environment& environment,
                  std::optional<std::chrono::milliseconds> effectiveTimeout,
                  const CancelFlags& cancelFlags)
{
    Result result;

    // The spawn calls exist and link everywhere; where the platform cannot
    // create a process they fail with an opaque errno, so refuse up front.
    if (!Platform::SupportsProcessCreation())
    {
        static bool s_reported = false;
        if (!s_reported)
        {
            s_reported = true;
            LOG_WARNING("VCS: version control is not available on this platform (no process "
                        "creation); every VCS command reports failure.");
        }
        result.success = false;
        result.exitCode = -1;
        result.error = "Version control is not available on this platform";
        return result;
    }
    if (executable.empty() || !std::filesystem::exists(executable))
    {
        result.success = false;
        result.error = "The version control tool was not found in a PATH folder or in its install folder. Install it, "
                       "put its folder on PATH, or set its full path in the version control settings.";
        return result;
    }

    std::filesystem::path wd = workingDir.empty() ? std::filesystem::current_path() : workingDir;
    if (!std::filesystem::exists(wd))
    {
        result.success = false;
        result.error = "Working directory does not exist";
        return result;
    }

#ifdef _WIN32
    std::wstring wCommand = command;
    std::wstring wWorkingDir = wd.wstring();
    std::optional<std::wstring> environmentBlock = Platform::BuildChildEnvironmentBlock(ToEnvironmentEdits(environment));
    if (!environmentBlock)
    {
        result.success = false;
        result.error = kInvalidEnvironmentName;
        return result;
    }

    WindowsChildPipe stdoutPipe;
    WindowsChildPipe stderrPipe;
    if (captureOutput)
    {
        if (!stdoutPipe.Create() || !stderrPipe.Create())
        {
            result.success = false;
            result.error = "Failed to create pipes";
            return result;
        }
    }

    // Restrict handle inheritance to only this child's stdout and stderr write ends
    // so concurrent VCS commands on other threads never inherit each other's pipes.
    STARTUPINFOEXW startupInfoEx{};
    startupInfoEx.StartupInfo.cb = sizeof(STARTUPINFOW);
    SIZE_T attrSize = 0;
    std::vector<unsigned char> attrStorage;
    LPPROC_THREAD_ATTRIBUTE_LIST attrList = nullptr;
    bool attrInited = false;
    bool extended = false;
    HANDLE inheritHandles[2] = {nullptr, nullptr};

    if (captureOutput)
    {
        startupInfoEx.StartupInfo.hStdOutput = stdoutPipe.Write.Get();
        startupInfoEx.StartupInfo.hStdError = stderrPipe.Write.Get();
        startupInfoEx.StartupInfo.hStdInput = nullptr;
        startupInfoEx.StartupInfo.dwFlags = STARTF_USESTDHANDLES;

        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        if (attrSize != 0)
        {
            attrStorage.resize(attrSize);
            attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrStorage.data());
            attrInited = ::InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize) != 0;
            if (attrInited)
            {
                inheritHandles[0] = stdoutPipe.Write.Get();
                inheritHandles[1] = stderrPipe.Write.Get();
                extended = ::UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                       inheritHandles, sizeof(inheritHandles),
                                                       nullptr, nullptr) != 0;
            }
        }
        if (extended)
        {
            startupInfoEx.StartupInfo.cb = sizeof(STARTUPINFOEXW);
            startupInfoEx.lpAttributeList = attrList;
        }
    }

    if (cancelFlags.IsCancelled())
    {
        if (attrInited)
            ::DeleteProcThreadAttributeList(attrList);
        return MakeCancelledResult();
    }

    // CREATE_NO_WINDOW: a console VCS binary spawned from the GUI editor would
    // otherwise flash a console window on every status poll.
    const DWORD creationFlags = CREATE_NO_WINDOW | CREATE_SUSPENDED |
                                (extended ? EXTENDED_STARTUPINFO_PRESENT : 0u) |
                                (environmentBlock->empty() ? 0u : CREATE_UNICODE_ENVIRONMENT);

    PROCESS_INFORMATION piProcInfo{};
    const BOOL created = ::CreateProcessW(
        nullptr,
        wCommand.data(),
        nullptr,
        nullptr,
        captureOutput ? TRUE : FALSE,
        creationFlags,
        environmentBlock->empty() ? nullptr : environmentBlock->data(),
        wWorkingDir.c_str(),
        &startupInfoEx.StartupInfo,
        &piProcInfo);
    const DWORD createError = created != 0 ? 0u : ::GetLastError();

    if (attrInited)
        ::DeleteProcThreadAttributeList(attrList);

    stdoutPipe.Write.Reset();
    stderrPipe.Write.Reset();

    if (!created)
    {
        result.success = false;
        result.error = "Failed to create process: " + std::to_string(createError);
        return result;
    }

    ScopedHandle childProcess(piProcInfo.hProcess);
    ScopedHandle childThread(piProcInfo.hThread);

    // Held before its first instruction, so a cancellation, a timeout or an editor crash ends the VCS program and all
    // that it starts. When the system refuses the hold, a stop ends the program alone.
    Platform::ProcessTree tree;
    (void)tree.Hold(childProcess.Get());
    const bool cancelledBeforeStart = cancelFlags.IsCancelled();
    if (!cancelledBeforeStart && ::ResumeThread(childThread.Get()) == static_cast<DWORD>(-1))
    {
        const DWORD resumeError = ::GetLastError();
        childThread.Reset();
        TerminateWindowsProcessTree(tree, childProcess.Get());
        stdoutPipe.Read.Reset();
        stderrPipe.Read.Reset();
        ::WaitForSingleObject(childProcess.Get(), kTerminateWaitMs);
        result.success = false;
        result.exitCode = -1;
        result.error = "Failed to resume process: " + std::to_string(resumeError);
        return result;
    }
    childThread.Reset();

    std::string output;
    std::string errorOutput;
    const std::optional<Clock::time_point> deadline =
        effectiveTimeout ? std::optional<Clock::time_point>(Clock::now() + *effectiveTimeout) : std::nullopt;
    StopReason stopReason = cancelledBeforeStart ? StopReason::Cancelled : StopReason::None;
    bool childExited = false;
    DWORD waitError = 0;

    while (stopReason == StopReason::None)
    {
        if (cancelFlags.IsCancelled())
        {
            stopReason = StopReason::Cancelled;
            break;
        }

        // The one deadline check. Every pass reaches it, also a pass after a read, so a child that keeps the pipes
        // full is stopped at the deadline.
        if (deadline && Clock::now() >= *deadline)
        {
            if (::WaitForSingleObject(childProcess.Get(), 0) == WAIT_OBJECT_0)
                childExited = true;
            else
                stopReason = StopReason::TimedOut;
            break;
        }

        // Poll both pipes without blocking: a blocking read on stdout while the child
        // fills the stderr pipe would deadlock both processes.
        if (captureOutput && ReadAvailablePipes(stdoutPipe.Read.Get(), stderrPipe.Read.Get(), output, errorOutput))
            continue;

        DWORD waitMs = kPipePollIntervalMs;
        if (deadline)
        {
            const auto remainingMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - Clock::now()).count();
            if (remainingMs <= 0)
                waitMs = 1;
            else if (remainingMs < static_cast<long long>(waitMs))
                waitMs = static_cast<DWORD>(remainingMs);
        }

        const DWORD waitResult = ::WaitForSingleObject(childProcess.Get(), waitMs);
        if (waitResult == WAIT_OBJECT_0)
        {
            childExited = true;
            break;
        }
        if (waitResult != WAIT_TIMEOUT)
        {
            waitError = ::GetLastError();
            break;
        }
    }

    if (stopReason != StopReason::None)
    {
        TerminateWindowsProcessTree(tree, childProcess.Get());
        stdoutPipe.Read.Reset();
        stderrPipe.Read.Reset();
        ::WaitForSingleObject(childProcess.Get(), kTerminateWaitMs);
        result.success = false;
        result.exitCode = -1;
        result.stopReason = stopReason;
        result.output = std::move(output);
        result.error = BuildStopErrorMessage(errorOutput, stopReason, commandLabel, effectiveTimeout);
        return result;
    }

    if (!childExited)
    {
        TerminateWindowsProcessTree(tree, childProcess.Get());
        stdoutPipe.Read.Reset();
        stderrPipe.Read.Reset();
        ::WaitForSingleObject(childProcess.Get(), kTerminateWaitMs);
        result.success = false;
        result.exitCode = -1;
        result.output = std::move(output);
        result.error = "Failed to wait for process: " + std::to_string(waitError);
        return result;
    }

    if (captureOutput)
    {
        // What the child wrote just before it exited is still buffered in the pipes.
        // Stop draining early if cancelled, but report the child's actual exit.
        const Clock::time_point drainDeadline = Clock::now() + kPostExitDrainGrace;
        while (!cancelFlags.IsCancelled() && Clock::now() < drainDeadline &&
               ReadAvailablePipes(stdoutPipe.Read.Get(), stderrPipe.Read.Get(), output, errorOutput))
        {
        }
        stdoutPipe.Read.Reset();
        stderrPipe.Read.Reset();
    }

    DWORD exitCode = 0;
    result.exitCode = ::GetExitCodeProcess(childProcess.Get(), &exitCode) != 0 ? static_cast<int>(exitCode) : -1;
    result.success = (result.exitCode == 0);
    result.stopReason = StopReason::None;
    result.output = std::move(output);
    if (!errorOutput.empty())
        result.error = std::move(errorOutput);

    // A helper that the program leaves behind (git's fsmonitor daemon) goes on, as on macOS and Linux.
    tree.Release();

#else
    // Unix/Linux/macOS implementation
    std::optional<std::vector<std::string>> environmentEntries =
        Platform::BuildChildEnvironment(ToEnvironmentEdits(environment));
    if (!environmentEntries)
    {
        result.success = false;
        result.error = kInvalidEnvironmentName;
        return result;
    }

    PosixPipe stdoutPipe;
    PosixPipe stderrPipe;
    if (captureOutput)
    {
        if (!stdoutPipe.Create() || !stderrPipe.Create())
        {
            result.success = false;
            result.error = "Failed to create pipes";
            return result;
        }
    }

    if (cancelFlags.IsCancelled())
        return MakeCancelledResult();

    // Its own process group, so a timeout or a cancel ends the command and every process that it started.
    const Platform::StartedProgram child =
        Platform::StartProgram({.Program = command.front(),
                                .Arguments = command,
                                .Environment = std::move(*environmentEntries),
                                .WorkingDirectory = wd.string(),
                                .Stdout = captureOutput ? stdoutPipe.Write.Get() : Platform::kInheritedStream,
                                .Stderr = captureOutput ? stderrPipe.Write.Get() : Platform::kInheritedStream,
                                .Group = Platform::ProgramGroup::Own});
    if (child.Error != 0)
    {
        result.success = false;
        // One line, because a caller shows only the first line of an error.
        result.error = "Could not start '" + command.front() + "' in '" + wd.string() +
                       "': " + std::generic_category().message(child.Error) +
                       ". Check that this account may run the file and open the folder, or set the full path of the "
                       "tool in the version control settings.";
        return result;
    }
    const pid_t pid = child.Id;

    stdoutPipe.Write.Reset();
    stderrPipe.Write.Reset();

    std::string output;
    std::string errorOutput;
    const std::optional<Clock::time_point> deadline =
        effectiveTimeout ? std::optional<Clock::time_point>(Clock::now() + *effectiveTimeout) : std::nullopt;
    StopReason stopReason = StopReason::None;
    int status = 0;
    pid_t waited = 0;
    bool stdoutOpen = captureOutput;
    bool stderrOpen = captureOutput;
    PosixPipe idleWaitPipe;

    for (;;)
    {
        if (cancelFlags.IsCancelled())
        {
            stopReason = StopReason::Cancelled;
            break;
        }

        waited = ::waitpid(pid, &status, WNOHANG);
        if (waited < 0 && errno == EINTR)
            continue;
        if (waited != 0)
            break;

        int waitMs = kPipePollIntervalMs;
        if (deadline)
        {
            const Clock::time_point now = Clock::now();
            if (now >= *deadline)
            {
                stopReason = StopReason::TimedOut;
                break;
            }

            const auto remainingMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now).count();
            if (remainingMs <= 0)
                waitMs = 1;
            else if (remainingMs < static_cast<long long>(waitMs))
                waitMs = static_cast<int>(remainingMs);
        }

        if (captureOutput && (stdoutOpen || stderrOpen))
        {
            ReadAvailablePipes(stdoutPipe.Read.Get(), stdoutOpen, stderrPipe.Read.Get(), stderrOpen,
                               output, errorOutput, waitMs);
        }
        else
        {
            // Poll a parent-owned pipe whose write end stays open so poll() sleeps
            // cleanly for waitMs without busy-spinning when no child output pipe is open.
            if (!idleWaitPipe.Read.IsValid())
                idleWaitPipe.Create();
            if (idleWaitPipe.Read.IsValid())
            {
                pollfd waitFd{idleWaitPipe.Read.Get(), POLLIN, 0};
                ::poll(&waitFd, 1, waitMs);
            }
            else
            {
                ::poll(nullptr, 0, waitMs);
            }
        }
    }

    if (stopReason != StopReason::None)
    {
        Platform::SignalProcessGroup(pid, SIGKILL);
        stdoutPipe.Read.Reset();
        stderrPipe.Read.Reset();
        ReapPosixChild(pid, status);
        result.success = false;
        result.exitCode = -1;
        result.stopReason = stopReason;
        result.output = std::move(output);
        result.error = BuildStopErrorMessage(errorOutput, stopReason, commandLabel, effectiveTimeout);
        return result;
    }

    if (captureOutput)
    {
        // What the child wrote just before it exited is still buffered in the pipes.
        // Stop draining early if cancelled, but report the child's actual exit.
        const Clock::time_point drainDeadline = Clock::now() + kPostExitDrainGrace;
        while (!cancelFlags.IsCancelled() && Clock::now() < drainDeadline && (stdoutOpen || stderrOpen) &&
               ReadAvailablePipes(stdoutPipe.Read.Get(), stdoutOpen, stderrPipe.Read.Get(), stderrOpen,
                                  output, errorOutput, 0))
        {
        }
        stdoutPipe.Read.Reset();
        stderrPipe.Read.Reset();
    }

    result.exitCode = (waited == pid && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
    result.success = (result.exitCode == 0);
    result.stopReason = StopReason::None;
    result.output = std::move(output);
    if (!errorOutput.empty())
        result.error = std::move(errorOutput);
#endif // _WIN32

    return result;
}

} // namespace

} // namespace GameEngine
