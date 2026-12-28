// Every test executable compiles this file before its own sources. At the start, the program makes a temp folder of
// its own, its temp root, and sets the temp variables to it, so two runs never share a temp folder. At the exit, the
// process that made the root removes it, so a test run leaves nothing in the temp folder of the user. On Windows it
// also takes out of the Recycle Bin what the program deleted from its root, and nothing else.
#include "RecycleBinItems.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"

#include "Types/PathUtils.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <signal.h>
#endif

#if defined(_MSC_VER)
// The initializers of this file run in the library group, before the initializers of the program's own files.
#  pragma warning(disable : 4073)
#  pragma init_seg(lib)
#endif

namespace
{
namespace fs = std::filesystem;
using GameEngine::PathToUtf8;
using GameEngine::TestUtils::GetProcessIdForTests;
using GameEngine::TestUtils::ProcessIdOfTempRoot;

// This file cannot link the Platform module (a helper program links no module, and a program that links Engine must
// not link Platform again), so it has its own copy of Platform::IsProcessRunning.
bool IsProcessRunning(std::uint64_t processId)
{
#if defined(_WIN32)
    // An ended process stays open while a handle to it exists; its handle is signaled from the moment it ends.
    const HANDLE process = ::OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(processId));
    if (!process)
        return ::GetLastError() == ERROR_ACCESS_DENIED;
    const bool running = ::WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    ::CloseHandle(process);
    return running;
#else
    // kill(pid, 0) sends no signal: 0 when the process exists, EPERM when it exists and belongs to another user.
    return ::kill(static_cast<pid_t>(processId), 0) == 0 || errno == EPERM;
#endif
}

// Sets the variables that the standard library reads for temp_directory_path(): TMPDIR on macOS and Linux, TMP and
// TEMP on Windows (TEMP is also the variable of GoogleTest's TempDir()). The value ends in a separator, as the temp
// folder that macOS and Windows give.
void SetTempVariables(const fs::path& folder)
{
    const fs::path value = folder / fs::path();
#if defined(_WIN32)
    ::_wputenv_s(L"TMP", value.c_str());
    ::_wputenv_s(L"TEMP", value.c_str());
#else
    ::setenv("TMPDIR", value.c_str(), 1);
#endif
}

// Removes each temp root in `base` whose process has ended: a run that crashed or was killed left it there.
void RemoveRootsOfEndedProcesses(const fs::path& base)
{
    std::error_code error;
    for (fs::directory_iterator entry(base, error), end; !error && entry != end; entry.increment(error))
    {
        const std::optional<std::uint64_t> processId = ProcessIdOfTempRoot(PathToUtf8(entry->path().filename()));
        if (!processId || IsProcessRunning(*processId))
            continue;
        std::error_code removeError;
        fs::remove_all(entry->path(), removeError);
    }
}

class TestTempRoot
{
  public:
    TestTempRoot()
    {
        std::error_code error;
        const fs::path temp = fs::temp_directory_path(error);
        if (error)
            return;
        const fs::path base = temp.has_filename() ? temp : temp.parent_path();
        // A program that a test started (a death-test child, a helper program) writes into the root of its parent.
        if (ProcessIdOfTempRoot(PathToUtf8(base.filename())))
            return;

        RemoveRootsOfEndedProcesses(base);
        const std::uint64_t processId = GetProcessIdForTests();
        const fs::path root = base / GameEngine::TestUtils::TempRootName(processId);
        // No other live process has this id, so a root of this name is from an ended process.
        fs::remove_all(root, error);
        if (!fs::create_directory(root, error))
        {
            std::fprintf(stderr, "Test temp root: cannot make %s (%s). The tests of this program write into %s.\n",
                         PathToUtf8(root).c_str(), error.message().c_str(), PathToUtf8(base).c_str());
            return;
        }
        m_Root = root;
        m_OwnerProcessId = processId;
        SetTempVariables(m_Root);
        // A dotnet build leaves MSBuild processes that a later build of any process reuses. Their temp folder is this
        // root, and a build fails when it reuses one whose root is gone. So the builds of this program leave none.
        GameEngine::Testing::SetEnvVar("MSBUILDDISABLENODEREUSE", "1");
    }

    // A forked death-test child has a copy of this object and another process id, so it removes nothing.
    ~TestTempRoot()
    {
        if (m_Root.empty() || GetProcessIdForTests() != m_OwnerProcessId)
            return;
        std::error_code error;
#if defined(_WIN32)
        const fs::path root = fs::weakly_canonical(m_Root, error);
        if (!error)
            GameEngine::TestUtils::RemoveFromRecycleBin(root, m_Start);
#endif
        fs::remove_all(m_Root, error);
        if (error)
            std::fprintf(stderr, "Test temp root: cannot remove %s (%s). The next start of a test program removes it.\n",
                         PathToUtf8(m_Root).c_str(), error.message().c_str());
    }

    TestTempRoot(const TestTempRoot&) = delete;
    TestTempRoot& operator=(const TestTempRoot&) = delete;

  private:
    fs::path m_Root;
    std::uint64_t m_OwnerProcessId = 0;
#if defined(_WIN32)
    // The file system keeps coarser times than the clock.
    const fs::file_time_type m_Start = fs::file_time_type::clock::now() - std::chrono::seconds(2);
#endif
};

// It runs before the initializers of the program's own files: the linker puts this file before them, and ELF also
// sorts it by its priority. The objects of a module that links as an OBJECT library can come before it.
#if defined(__ELF__)
[[maybe_unused]] const TestTempRoot s_TestTempRoot __attribute__((init_priority(101)));
#else
[[maybe_unused]] const TestTempRoot s_TestTempRoot;
#endif
} // namespace
