#include "Platform/ProgramStart.h"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#if !defined(__EMSCRIPTEN__)
#include <algorithm>
#include <signal.h>
#include <spawn.h>
#endif
#if defined(__APPLE__)
#include <Availability.h>
#endif

namespace GameEngine::Platform
{

#if defined(__EMSCRIPTEN__)
StartedProgram StartProgram(const ProgramStart& /*start*/)
{
    return {.Error = ENOSYS};
}
#else
namespace
{
// The file actions and the attributes of one posix_spawn. A failed init leaves them invalid, and each use returns that.
struct SpawnPlan
{
    SpawnPlan()
    {
        posix_spawn_file_actions_init(&Actions);
        posix_spawnattr_init(&Attributes);
    }
    ~SpawnPlan()
    {
        posix_spawn_file_actions_destroy(&Actions);
        posix_spawnattr_destroy(&Attributes);
    }
    SpawnPlan(const SpawnPlan&) = delete;
    SpawnPlan& operator=(const SpawnPlan&) = delete;

    posix_spawn_file_actions_t Actions;
    posix_spawnattr_t Attributes;
};

// Whether this process has the stream `number`. When it is closed, a pipe of this process can get the number; the
// close-on-exec flag of the pipe tells the two apart.
bool HasStream(int number)
{
    const int flags = ::fcntl(number, F_GETFD);
    return flags >= 0 && (flags & FD_CLOEXEC) == 0;
}

// One stream of a ProgramStart. A descriptor that is itself 0 to 2, as a pipe gets when this process has a stream
// closed, is copied above them: the stream that is set first would overwrite it.
class StreamSource
{
public:
    explicit StreamSource(int stream) : m_Stream(stream)
    {
        if (stream < STDIN_FILENO || stream > STDERR_FILENO)
            return;
        m_Copy = ::fcntl(stream, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        m_Error = m_Copy < 0 ? errno : 0;
        m_Stream = m_Copy;
    }
    ~StreamSource()
    {
        if (m_Copy >= 0)
            ::close(m_Copy);
    }
    StreamSource(const StreamSource&) = delete;
    StreamSource& operator=(const StreamSource&) = delete;

    // Makes it the stream `number` of the program. Returns an errno, or 0.
    int AddTo(posix_spawn_file_actions_t& actions, int number) const
    {
        if (m_Error != 0)
            return m_Error;
        if (m_Stream == kNullStream || (m_Stream == kInheritedStream && !HasStream(number)))
            return posix_spawn_file_actions_addopen(&actions, number, "/dev/null", O_RDWR, 0);
        if (m_Stream != kInheritedStream)
            return posix_spawn_file_actions_adddup2(&actions, m_Stream, number);
#if defined(__APPLE__)
        return posix_spawn_file_actions_addinherit_np(&actions, number);
#else
        return 0;
#endif
    }

private:
    int m_Stream;
    int m_Copy = -1;
    int m_Error = 0;
};

// Returns an errno, or 0. macOS has the standard posix_spawn_file_actions_addchdir only from macOS 26, where the _np
// spelling is deprecated; an older macOS has only the _np spelling.
int AddWorkingDirectory(posix_spawn_file_actions_t& actions, const std::string& directory)
{
    if (directory.empty())
        return 0;
#if defined(__APPLE__)
    if (__builtin_available(macOS 26.0, *))
        return posix_spawn_file_actions_addchdir(&actions, directory.c_str());
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return posix_spawn_file_actions_addchdir_np(&actions, directory.c_str());
#pragma clang diagnostic pop
#else
    return posix_spawn_file_actions_addchdir_np(&actions, directory.c_str());
#endif
}

// Every signal has its default action and none is blocked, whatever this process and the calling thread have set, such
// as the SIGPIPE that the C# runtime ignores. Returns an errno, or 0.
int AddDefaultSignals(posix_spawnattr_t& attributes)
{
    sigset_t every;
    sigfillset(&every);
    sigset_t none;
    sigemptyset(&none);
    return std::max(posix_spawnattr_setsigdefault(&attributes, &every), posix_spawnattr_setsigmask(&attributes, &none));
}

short SpawnFlags(ProgramGroup group)
{
    int flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
#if defined(__APPLE__)
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    if (group == ProgramGroup::Own)
        flags |= POSIX_SPAWN_SETPGROUP;
    if (group == ProgramGroup::OwnSession)
        flags |= POSIX_SPAWN_SETSID;
    return static_cast<short>(flags);
}

// The null-terminated form that posix_spawn reads. It does not write to the text.
std::vector<char*> ToPointers(const std::vector<std::string>& texts)
{
    std::vector<char*> pointers;
    pointers.reserve(texts.size() + 1);
    for (const std::string& text : texts)
        pointers.push_back(const_cast<char*>(text.c_str()));
    pointers.push_back(nullptr);
    return pointers;
}
} // namespace

StartedProgram StartProgram(const ProgramStart& start)
{
    const StreamSource input(start.Stdin);
    const StreamSource output(start.Stdout);
    const StreamSource errors(start.Stderr);
    SpawnPlan plan;
    const int planError = std::max({input.AddTo(plan.Actions, STDIN_FILENO), output.AddTo(plan.Actions, STDOUT_FILENO),
                                    errors.AddTo(plan.Actions, STDERR_FILENO),
                                    AddWorkingDirectory(plan.Actions, start.WorkingDirectory),
                                    AddDefaultSignals(plan.Attributes),
                                    posix_spawnattr_setflags(&plan.Attributes, SpawnFlags(start.Group))});
    if (planError != 0)
        return {.Error = planError};

    pid_t id = -1;
    const int startError = posix_spawn(&id, start.Program.c_str(), &plan.Actions, &plan.Attributes,
                                       ToPointers(start.Arguments).data(), ToPointers(start.Environment).data());
    if (startError != 0)
        return {.Error = startError};
    return {.Id = id};
}
#endif

bool CreateProgramPipe(int (&ends)[2])
{
#if defined(__linux__)
    return ::pipe2(ends, O_CLOEXEC) == 0;
#else
#if defined(__MAC_27_0)
    if (__builtin_available(macOS 27.0, *))
        return ::pipe2(ends, O_CLOEXEC) == 0;
#endif
    if (::pipe(ends) != 0)
        return false;
    ::fcntl(ends[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(ends[1], F_SETFD, FD_CLOEXEC);
    return true;
#endif
}

} // namespace GameEngine::Platform
