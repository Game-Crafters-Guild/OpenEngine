#pragma once

#if !defined(_WIN32)
#include <cstdint>
#include <string>
#include <vector>

#include <sys/types.h>

namespace GameEngine::Platform
{
/// A stream of a started program that is the one of this process, or /dev/null when this process has it closed.
inline constexpr int kInheritedStream = -1;
/// A stream of a started program that is /dev/null.
inline constexpr int kNullStream = -2;

/// The process group that a started program gets.
enum class ProgramGroup : uint8_t
{
    /// The group of this process.
    Inherited,
    /// A group that the program leads (SignalProcessGroup).
    Own,
    /// A session, and so a group, that the program leads (SignalSession). It has no terminal, so a tool that asks for a
    /// password fails there; in a background group of this terminal it stops and waits forever.
    OwnSession,
};

/// What StartProgram starts.
struct ProgramStart
{
    /// The path of the program; a relative one starts at WorkingDirectory. No shell and no PATH search: FindPrograms
    /// finds a name.
    std::string Program;
    /// The program's argv, which begins with its own name.
    std::vector<std::string> Arguments;
    /// The program's whole environment, as BuildChildEnvironment gives it.
    std::vector<std::string> Environment;
    /// The program's working directory; empty is the one of this process.
    std::string WorkingDirectory;
    /// The program's streams: an open descriptor of this process, kInheritedStream or kNullStream. The caller closes its
    /// descriptor after the start.
    int Stdin = kInheritedStream;
    int Stdout = kInheritedStream;
    int Stderr = kInheritedStream;
    ProgramGroup Group = ProgramGroup::Inherited;
};

/// The program that StartProgram started, or why it did not.
struct StartedProgram
{
    /// The process id, for the caller's waitpid; not positive when the program did not start.
    pid_t Id = -1;
    /// The errno of a start that failed; 0 after a start.
    int Error = 0;
};

/// Starts a program and returns once it runs, so a signal to its id never reaches a copy of this process. It begins with
/// the default action for every signal and with none blocked. On macOS it gets its three streams and no other
/// descriptor of this process: a pipe that another thread makes at that moment would have its reader wait for the end
/// of the program. On the web it fails with ENOSYS.
StartedProgram StartProgram(const ProgramStart& start);

/// Makes a pipe for a stream of a started program, read end first, with both ends close-on-exec. Linux and macOS 27 set
/// that together with the pipe. An older macOS sets it a moment later: a program that StartProgram starts then does not
/// inherit the pipe, one that other code starts can. False with errno set when the system gives none.
bool CreateProgramPipe(int (&ends)[2]);
} // namespace GameEngine::Platform
#else
#include <string>

struct _PROCESS_INFORMATION; // PROCESS_INFORMATION of windows.h

namespace GameEngine::Platform
{
/// What StartProgram starts.
struct ProgramStart
{
    /// The program's full path in the form of QuoteWindowsArgument, then its arguments as the program reads them.
    std::wstring CommandLine;
    /// The program's whole environment, as BuildChildEnvironmentBlock gives it; empty is the one of this process.
    std::wstring EnvironmentBlock;
    /// The program's working directory; empty is the one of this process.
    std::wstring WorkingDirectory;
    /// The program's streams: a HANDLE of this process, or null for none. One that is not inheritable counts as none.
    /// The caller closes its handles after the start.
    void* Stdin = nullptr;
    void* Stdout = nullptr;
    void* Stderr = nullptr;
    /// Creation flags of CreateProcessW; those of the environment and of the streams are added.
    unsigned long CreationFlags = 0;
};

/// Starts a program that gets its three streams and no other handle of this process: a file or a pipe that a program
/// gets stays open until it ends, though this process has closed it. False, with the system's error in GetLastError,
/// when it did not start. The caller closes both handles in `started`.
bool StartProgram(ProgramStart start, _PROCESS_INFORMATION& started);
} // namespace GameEngine::Platform
#endif
