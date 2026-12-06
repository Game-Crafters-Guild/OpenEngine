// NativeBuildLock: the make program of a generated module project. It runs Ninja (GE_NATIVE_NINJA of the
// environment or of the tree's CMakeCache.txt) under <GE_NATIVE_ACTIVE_DIR>/NativeBuild.lock and returns
// Ninja's exit code. When GE_NATIVE_BUILD_LOCK is set, a parent holds the lock and Ninja runs without it.

#include "FileSystem/ScopedFileLock.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "Types/PathUtils.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

namespace
{
namespace fs = std::filesystem;
namespace ns = GameEngine::NativeScripting;
using GameEngine::FileSystem::ScopedFileLock;

// The exit code of a build that did not start: the tool found no Ninja, no build tree or no lock.
constexpr int kNotStarted = 1;

std::optional<fs::path> EnvironmentPath(const char* name)
{
#if defined(_WIN32)
    const std::wstring wideName(name, name + std::char_traits<char>::length(name));
    const wchar_t* value = ::_wgetenv(wideName.c_str());
    if (value == nullptr || *value == L'\0')
        return std::nullopt;
    return fs::path(value);
#else
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0')
        return std::nullopt;
    return fs::path(value);
#endif
}

// The value of `name` in a CMakeCache.txt, whose lines read "NAME:TYPE=value"; nullopt when absent.
std::optional<std::string> CacheValue(const fs::path& cacheFile, std::string_view name)
{
    std::ifstream in(cacheFile);
    for (std::string line; std::getline(in, line);)
    {
        if (line.size() <= name.size() || line.compare(0, name.size(), name) != 0 || line[name.size()] != ':')
            continue;
        const std::size_t equals = line.find('=', name.size());
        if (equals == std::string::npos)
            continue;
        std::string value = line.substr(equals + 1);
        if (!value.empty() && value.back() == '\r')
            value.pop_back();
        return value;
    }
    return std::nullopt;
}

struct BuildTree
{
    fs::path Ninja;
    fs::path ActiveDir;
};

// The build tree at `start` or above it whose CMakeCache.txt names Ninja and the active folder. A
// try_compile tree has a cache of its own without the two values, so the walk goes on above it.
std::optional<BuildTree> FindBuildTree(fs::path start)
{
    std::error_code ec;
    for (fs::path folder = fs::absolute(start, ec); !folder.empty(); folder = folder.parent_path())
    {
        const fs::path cacheFile = folder / "CMakeCache.txt";
        if (fs::is_regular_file(cacheFile, ec))
        {
            const std::optional<std::string> ninja = CacheValue(cacheFile, ns::kNinjaCacheVariable);
            const std::optional<std::string> activeDir = CacheValue(cacheFile, ns::kActiveDirCacheVariable);
            if (ninja && activeDir)
                return BuildTree{GameEngine::PathFromUtf8(*ninja), GameEngine::PathFromUtf8(*activeDir)};
        }
        if (folder == folder.parent_path())
            break;
    }
    return std::nullopt;
}

// The folder that Ninja builds: the argument after "-C", else the current folder.
fs::path StartFolder(int argc, char** argv)
{
    for (int index = 1; index + 1 < argc; ++index)
    {
        if (std::string_view(argv[index]) == "-C")
            return GameEngine::PathFromUtf8(argv[index + 1]);
    }
    std::error_code ec;
    return fs::current_path(ec);
}

#if defined(_WIN32)
// The arguments of this process as the caller wrote them: the command line after the program name. The
// program name ends at the first space or tab outside quotes; a quote only toggles that state.
std::wstring_view ArgumentsAfterProgram(std::wstring_view commandLine)
{
    bool quoted = false;
    std::size_t index = 0;
    for (; index < commandLine.size(); ++index)
    {
        const wchar_t c = commandLine[index];
        if (c == L'"')
            quoted = !quoted;
        else if (!quoted && (c == L' ' || c == L'\t'))
            break;
    }
    return commandLine.substr(index);
}

// Runs Ninja with this process's arguments, unchanged, and returns its exit code. Ninja and every process
// that it starts are in a job that ends with this process, so no compiler writes the tree after the lock is
// released.
int RunNinja(const fs::path& ninja, const fs::path& lockFile, int, char**)
{
    const std::string_view lockVariable = ns::kLockHeldEnvironmentVariable;
    ::SetEnvironmentVariableW(std::wstring(lockVariable.begin(), lockVariable.end()).c_str(), lockFile.c_str());
    std::wstring commandLine = L"\"" + ninja.native() + L"\"";
    commandLine += ArgumentsAfterProgram(::GetCommandLineW());

    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job != nullptr)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!::CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr,
                          &startup, &process))
    {
        std::fprintf(stderr, "NativeBuildLock: cannot start Ninja at '%s': %s\n",
                     GameEngine::PathToUtf8(ninja).c_str(),
                     std::system_category().message(static_cast<int>(::GetLastError())).c_str());
        if (job != nullptr)
            ::CloseHandle(job);
        return kNotStarted;
    }
    if (job != nullptr)
        ::AssignProcessToJobObject(job, process.hProcess);
    ::ResumeThread(process.hThread);
    ::CloseHandle(process.hThread);
    ::WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exitCode = kNotStarted;
    ::GetExitCodeProcess(process.hProcess, &exitCode);
    ::CloseHandle(process.hProcess);
    if (job != nullptr)
        ::CloseHandle(job);
    return static_cast<int>(exitCode);
}
#else
// Runs Ninja with this process's arguments and returns its exit code (128 + the signal that ended it).
int RunNinja(const fs::path& ninja, const fs::path& lockFile, int argc, char** argv)
{
    ::setenv(ns::kLockHeldEnvironmentVariable, lockFile.c_str(), 1);
    std::string program = ninja.string();
    std::vector<char*> arguments{program.data()};
    for (int index = 1; index < argc; ++index)
        arguments.push_back(argv[index]);
    arguments.push_back(nullptr);
    pid_t child = 0;
    if (::posix_spawn(&child, program.c_str(), nullptr, nullptr, arguments.data(), environ) != 0)
    {
        std::fprintf(stderr, "NativeBuildLock: cannot start Ninja at '%s'\n", program.c_str());
        return kNotStarted;
    }
    int status = 0;
    // Only a signal that interrupted the wait is waited out again; any other error ends the build.
    while (::waitpid(child, &status, 0) < 0)
    {
        if (errno != EINTR)
            return kNotStarted;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : kNotStarted;
}
#endif
} // namespace

int main(int argc, char** argv)
{
    const std::optional<fs::path> heldLock = EnvironmentPath(ns::kLockHeldEnvironmentVariable);
    std::optional<fs::path> ninja = EnvironmentPath(ns::kNinjaCacheVariable);
    std::optional<BuildTree> tree;
    if (!ninja || !heldLock)
        tree = FindBuildTree(StartFolder(argc, argv));
    if (!ninja && tree)
        ninja = tree->Ninja;
    if (!ninja || (!heldLock && !tree))
    {
        std::fprintf(stderr,
                     "NativeBuildLock: this folder is not a build tree of a generated native module project. "
                     "Configure the project through the generated presets (CMakeUserPresets.json) and build again.\n");
        return kNotStarted;
    }
    if (heldLock)
        return RunNinja(*ninja, *heldLock, argc, argv);

    std::error_code ec;
    fs::create_directories(tree->ActiveDir, ec);
    const fs::path lockFile = tree->ActiveDir / ns::kNativeBuildLockFileName;
    {
        const ScopedFileLock attempt(lockFile, ScopedFileLock::Mode::Exclusive, /*wait=*/false);
        if (attempt.IsLocked())
            return RunNinja(*ninja, lockFile, argc, argv);
    }
    std::printf("Another build of this project is running. This build starts when it ends.\n");
    std::fflush(stdout);
    const ScopedFileLock lock(lockFile);
    if (!lock.IsLocked())
    {
        std::fprintf(stderr, "NativeBuildLock: %s\n", lock.FailureReason().c_str());
        return kNotStarted;
    }
    return RunNinja(*ninja, lockFile, argc, argv);
}
