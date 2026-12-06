// Platform::LaunchDetached on Windows: which program a detached start runs, and the arguments that it receives.
// The DetachedStartProbe fixture has no window: each copy writes its mark file into its own folder and exits at once.

#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include "../ScopedCurrentPath.h"
#include "../TestEnvVar.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>

#  include <tlhelp32.h>

#  include <chrono>
#  include <filesystem>
#  include <fstream>
#  include <initializer_list>
#  include <optional>
#  include <string>
#  include <system_error>
#  include <thread>
#  include <vector>

namespace {
constexpr const char* kProbeName = "DetachedStartProbe.exe";
// A made-up program name that no installed tool has: the tests copy the probe under it.
constexpr const char* kStandInFile = "ge-detached-stand-in-4c7e.exe";
constexpr const char* kMarkFile = "detached-start-mark.txt";
// The longest time that a started copy may take to write its mark and exit.
constexpr std::chrono::seconds kMarkBound{10};
constexpr std::chrono::milliseconds kPollInterval{50};
// Lets the system search the current folder for a bare name, as in an Editor that a user starts: some shells set
// NoDefaultCurrentDirectoryInExePath, which makes that search skip the current folder.
const char* const kSkipCurrentFolderVariable = "NoDefaultCurrentDirectoryInExePath";

std::filesystem::path CopyProbeAsStandIn(const std::filesystem::path& folder)
{
    std::filesystem::create_directories(folder);
    const std::filesystem::path copy = folder / kStandInFile;
    std::filesystem::copy_file(GameEngine::Platform::GetExecutablePath().parent_path() / kProbeName, copy);
    return copy;
}

bool IsUnder(const std::filesystem::path& file, const std::filesystem::path& root)
{
    std::error_code fileError;
    std::error_code rootError;
    const std::filesystem::path realFile = std::filesystem::weakly_canonical(file, fileError);
    const std::filesystem::path realRoot = std::filesystem::weakly_canonical(root, rootError);
    const std::filesystem::path relative = realFile.lexically_relative(realRoot);
    return !fileError && !rootError && !relative.empty() && *relative.begin() != "..";
}

// The process ids of the running copies of the stand-in whose program file is under `root`.
std::vector<DWORD> CopiesRunningUnder(const std::filesystem::path& root)
{
    std::vector<DWORD> processIds;
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return processIds;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = ::Process32FirstW(snapshot, &entry); more; more = ::Process32NextW(snapshot, &entry))
    {
        if (std::filesystem::path(entry.szExeFile) != kStandInFile)
            continue;
        const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (process == nullptr)
            continue;
        wchar_t image[MAX_PATH];
        DWORD imageLength = MAX_PATH;
        if (::QueryFullProcessImageNameW(process, 0, image, &imageLength) &&
            IsUnder(std::filesystem::path(std::wstring_view(image, imageLength)), root))
            processIds.push_back(entry.th32ProcessID);
        ::CloseHandle(process);
    }
    ::CloseHandle(snapshot);
    return processIds;
}

// The first of `folders` that holds a mark within kMarkBound, or nothing.
std::optional<std::filesystem::path> WaitForMark(std::initializer_list<std::filesystem::path> folders)
{
    const auto deadline = std::chrono::steady_clock::now() + kMarkBound;
    for (;;)
    {
        for (const std::filesystem::path& folder : folders)
        {
            std::error_code error;
            if (std::filesystem::is_regular_file(folder / kMarkFile, error))
                return folder;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            return std::nullopt;
        std::this_thread::sleep_for(kPollInterval);
    }
}

// Fails the test with each process id when a copy under `root` still runs after kMarkBound, so none is left behind.
void ExpectNoCopyLeftRunning(const std::filesystem::path& root)
{
    const auto deadline = std::chrono::steady_clock::now() + kMarkBound;
    while (!CopiesRunningUnder(root).empty() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(kPollInterval);
    for (const DWORD processId : CopiesRunningUnder(root))
        ADD_FAILURE() << "a started copy of the stand-in still runs: process id " << processId;
}

std::vector<std::string> ReadMark(const std::filesystem::path& folder)
{
    std::vector<std::string> lines;
    std::ifstream mark(folder / kMarkFile, std::ios::binary);
    for (std::string line; std::getline(mark, line);)
        lines.push_back(line);
    return lines;
}
} // namespace

// The Editor's current folder is the root of the open project, so the test makes a current folder of its own.
TEST(LaunchDetachedTests, StartsABareNameFromPathAndNotFromTheCurrentFolder)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("detached launch current folder"));
    const std::filesystem::path current = directory.Path() / "current";
    const std::filesystem::path onPath = directory.Path() / "on-path";
    CopyProbeAsStandIn(current);
    CopyProbeAsStandIn(onPath);
    const GameEngine::Testing::ScopedEnvVar searchCurrentFolder(kSkipCurrentFolderVariable, "");
    const GameEngine::Testing::ScopedEnvVar path("PATH", GameEngine::PathToUtf8(onPath));
    const GameEngine::TestUtils::ScopedCurrentPath currentGuard(current);
    ASSERT_TRUE(currentGuard.IsActive());

    EXPECT_TRUE(GameEngine::Platform::LaunchDetached(kStandInFile));

    EXPECT_EQ(WaitForMark({current, onPath}), std::optional<std::filesystem::path>(onPath));
    ExpectNoCopyLeftRunning(directory.Path());
}

// The test changes the current folder because a relative path is read against it.
TEST(LaunchDetachedTests, StartsNothingForARelativePathWithAFolder)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("detached launch relative path"));
    const std::filesystem::path current = directory.Path() / "current";
    CopyProbeAsStandIn(current / "tools");
    const GameEngine::TestUtils::ScopedCurrentPath currentGuard(current);
    ASSERT_TRUE(currentGuard.IsActive());

    EXPECT_FALSE(GameEngine::Platform::LaunchDetached(std::filesystem::path("tools") / kStandInFile));

    EXPECT_EQ(WaitForMark({current / "tools"}), std::nullopt);
    ExpectNoCopyLeftRunning(directory.Path());
}

TEST(LaunchDetachedTests, HandsAnArgumentThatEndsInABackslashToTheProgramWhole)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("detached launch arguments"));
    const std::filesystem::path program = CopyProbeAsStandIn(directory.Path() / "program");
    const std::string folderWithSeparator = GameEngine::PathToUtf8(directory.Path().lexically_normal()) + "\\";

    EXPECT_TRUE(GameEngine::Platform::LaunchDetached(program, {folderWithSeparator, "second"}));

    EXPECT_EQ(WaitForMark({program.parent_path()}), std::optional<std::filesystem::path>(program.parent_path()));
    EXPECT_EQ(ReadMark(program.parent_path()), (std::vector<std::string>{"2", folderWithSeparator, "second"}));
    ExpectNoCopyLeftRunning(directory.Path());
}

// Never run against a launch that starts command scripts: the script would open a console window on the desktop.
// ShellExecuteProgram returns false only when it refused the program or the shell started nothing, so false is the check.
TEST(LaunchDetachedTests, StartsNoCommandScriptGivenByItsFullPath)
{
    const GameEngine::TestUtils::ScopedTempDir directory(
        GameEngine::TestUtils::MakeUniqueTempDirectory("detached launch command script"));
    const std::filesystem::path script = directory.Path() / "ge-detached-stand-in-4c7e.cmd";
    std::ofstream(script, std::ios::binary) << "@echo detached-stand-in\r\n";

    EXPECT_FALSE(GameEngine::Platform::LaunchDetached(script));
}
#endif
