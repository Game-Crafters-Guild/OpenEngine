// StartProgram: which streams, handles or descriptors, and signal settings the started program has, and the error of a
// start that fails.

#include <gtest/gtest.h>

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include "InheritablePipe.h"
#include "Platform/Process.h"
#include "Platform/ProgramStart.h"

#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
using namespace GameEngine;

// Every wait of these tests ends by this bound; the programs that they start end within milliseconds.
constexpr std::chrono::seconds kWaitBound{5};
constexpr std::chrono::milliseconds kPollStep{10};

Platform::ProgramStart ShellStart(const std::string& command, std::vector<std::string> arguments = {})
{
    Platform::ProgramStart start{.Program = "/bin/sh",
                                 .Arguments = {"/bin/sh", "-c", command},
                                 .Environment = Platform::BuildChildEnvironment({}).value()};
    start.Arguments.insert(start.Arguments.end(), arguments.begin(), arguments.end());
    return start;
}

// The wait status of the program, which is killed when it does not end within the bound; -1 when it did not start.
int WaitForStatus(const Platform::StartedProgram& program)
{
    if (program.Error != 0)
        return -1;
    const auto deadline = std::chrono::steady_clock::now() + kWaitBound;
    int status = 0;
    while (::waitpid(program.Id, &status, WNOHANG) == 0)
    {
        if (std::chrono::steady_clock::now() > deadline)
            ::kill(program.Id, SIGKILL);
        std::this_thread::sleep_for(kPollStep);
    }
    return status;
}

// Closes the stdin of this process and restores it at its end.
class ScopedClosedStdin
{
public:
    ScopedClosedStdin() : m_Saved(::fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, STDERR_FILENO + 1)) { ::close(STDIN_FILENO); }
    ~ScopedClosedStdin()
    {
        ::close(STDIN_FILENO);
        if (m_Saved < 0)
            return;
        ::dup2(m_Saved, STDIN_FILENO);
        ::close(m_Saved);
    }
    ScopedClosedStdin(const ScopedClosedStdin&) = delete;
    ScopedClosedStdin& operator=(const ScopedClosedStdin&) = delete;

private:
    int m_Saved;
};

// Ignores and blocks SIGTERM on this thread, and restores both at its end.
class ScopedIgnoredSigterm
{
public:
    ScopedIgnoredSigterm() : m_Handler(::signal(SIGTERM, SIG_IGN))
    {
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGTERM);
        ::pthread_sigmask(SIG_BLOCK, &blocked, &m_Mask);
    }
    ~ScopedIgnoredSigterm()
    {
        ::pthread_sigmask(SIG_SETMASK, &m_Mask, nullptr);
        ::signal(SIGTERM, m_Handler);
    }
    ScopedIgnoredSigterm(const ScopedIgnoredSigterm&) = delete;
    ScopedIgnoredSigterm& operator=(const ScopedIgnoredSigterm&) = delete;

private:
    void (*m_Handler)(int);
    sigset_t m_Mask;
};
} // namespace

#if defined(__APPLE__)
TEST(ProgramStart, TheProgramHoldsNoPipeOfThisProcess)
{
    const TestUtils::InheritablePipe pipe;
    ASSERT_TRUE(pipe.IsValid());

    const int status = WaitForStatus(
        Platform::StartProgram(ShellStart(TestUtils::kExitZeroWithoutDescriptor, {pipe.WriteEnd()})));

    EXPECT_EQ(status, 0) << "the program inherited descriptor " << pipe.WriteEnd();
}
#endif

TEST(ProgramStart, AStreamThatThisProcessHasClosedIsOpenInTheProgram)
{
    const ScopedClosedStdin closed;

    EXPECT_EQ(WaitForStatus(Platform::StartProgram(ShellStart("[ -e /dev/fd/0 ]"))), 0);
}

TEST(ProgramStart, APipeOfThisProcessWithTheNumberOfStdinIsNotTheStdinOfTheProgram)
{
    const ScopedClosedStdin closed;
    int ends[2] = {-1, -1};
    ASSERT_TRUE(Platform::CreateProgramPipe(ends));
    ASSERT_EQ(ends[0], STDIN_FILENO);

    Platform::ProgramStart start = ShellStart("exec cat");
    start.Stdout = ends[1];
    const Platform::StartedProgram program = Platform::StartProgram(start);
    ::close(ends[1]);

    EXPECT_EQ(WaitForStatus(program), 0) << "cat waits for the end of its own output";
}

TEST(ProgramStart, AStdoutPipeWithTheNumberOfStdinGetsTheOutput)
{
    const ScopedClosedStdin closed;
    int ends[2] = {-1, -1};
    ASSERT_TRUE(Platform::CreateProgramPipe(ends));
    // The pipe took number 0 for its read end. Give it to the write end.
    const int readEnd = ::fcntl(ends[0], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    ASSERT_EQ(::dup2(ends[1], STDIN_FILENO), STDIN_FILENO);
    ::close(ends[1]);

    Platform::ProgramStart start = ShellStart("echo text");
    start.Stdin = Platform::kNullStream;
    start.Stdout = STDIN_FILENO;
    const int status = WaitForStatus(Platform::StartProgram(start));
    ::close(STDIN_FILENO); // so that the read below has an end also when nothing wrote

    char buffer[16] = {};
    const ssize_t got = ::read(readEnd, buffer, sizeof(buffer));
    ::close(readEnd);
    EXPECT_EQ(status, 0);
    EXPECT_EQ(std::string(buffer, got > 0 ? static_cast<std::size_t>(got) : 0), "text\n");
}

TEST(ProgramStart, ASignalThatThisProcessIgnoresAndBlocksEndsTheProgram)
{
    const ScopedIgnoredSigterm ignored;
    const Platform::StartedProgram program = Platform::StartProgram(ShellStart("exec sleep 30"));
    ASSERT_EQ(program.Error, 0);

    ::kill(program.Id, SIGTERM);

    const int status = WaitForStatus(program);
    ASSERT_TRUE(WIFSIGNALED(status));
    EXPECT_EQ(WTERMSIG(status), SIGTERM);
}

#elif defined(_WIN32)
#include "Platform/Process.h"
#include "Platform/ProgramStart.h"

#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace
{
using namespace GameEngine;

// A program of the system folder; `arguments` begins with a space.
Platform::ProgramStart SystemProgramStart(std::wstring_view fileName, std::wstring_view arguments)
{
    Platform::ProgramStart start;
    start.CommandLine = Platform::QuoteWindowsArgument(Platform::SystemFolderProgram(fileName).native());
    start.CommandLine += arguments;
    start.CreationFlags = CREATE_NO_WINDOW;
    return start;
}

// A pipe with two inheritable ends.
class InheritablePipe
{
public:
    InheritablePipe()
    {
        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        ::CreatePipe(&m_Read, &m_Write, &inheritable, 0);
    }
    ~InheritablePipe()
    {
        ::CloseHandle(m_Read);
        CloseWriteEnd();
    }
    InheritablePipe(const InheritablePipe&) = delete;
    InheritablePipe& operator=(const InheritablePipe&) = delete;

    HANDLE WriteEnd() const { return m_Write; }

    // Closes the write end of this process. True when no other process holds it.
    bool EndsWithThisProcess()
    {
        CloseWriteEnd();
        return !::PeekNamedPipe(m_Read, nullptr, 0, nullptr, nullptr, nullptr) && ::GetLastError() == ERROR_BROKEN_PIPE;
    }

private:
    void CloseWriteEnd()
    {
        if (m_Write)
            ::CloseHandle(m_Write);
        m_Write = nullptr;
    }

    HANDLE m_Read = nullptr;
    HANDLE m_Write = nullptr;
};
} // namespace

// The program is suspended while the test looks, so it cannot end before.
TEST(ProgramStartTests, AStartWithoutAStreamGivesNoHandleOfThisProcess)
{
    InheritablePipe pipe;
    ASSERT_NE(pipe.WriteEnd(), nullptr);
    Platform::ProgramStart start = SystemProgramStart(L"cmd.exe", L" /C exit 7");
    start.CreationFlags |= CREATE_SUSPENDED;
    PROCESS_INFORMATION program{};

    ASSERT_TRUE(Platform::StartProgram(start, program)) << ::GetLastError();

    EXPECT_TRUE(pipe.EndsWithThisProcess()) << "the program holds the pipe";
    ::ResumeThread(program.hThread);
    ::WaitForSingleObject(program.hProcess, INFINITE);
    DWORD exitCode = 0;
    ::GetExitCodeProcess(program.hProcess, &exitCode);
    ::CloseHandle(program.hThread);
    ::CloseHandle(program.hProcess);
    EXPECT_EQ(exitCode, 7u);
}

TEST(ProgramStartTests, AStartOfAProgramThatDoesNotExistLeavesTheErrorOfTheSystem)
{
    const InheritablePipe pipe;
    ASSERT_NE(pipe.WriteEnd(), nullptr);
    Platform::ProgramStart start = SystemProgramStart(L"ge-no-such-program-4c7e.exe", L"");
    start.Stdout = pipe.WriteEnd();
    PROCESS_INFORMATION program{};

    const bool isStarted = Platform::StartProgram(start, program);

    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
    EXPECT_FALSE(isStarted);
}

#endif
