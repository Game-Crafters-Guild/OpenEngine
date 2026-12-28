// Unit tests for GameEngine::VCS external-diff scratch helpers: exact binary
// writes, unique per-call filenames, non-ASCII filenames, dead-PID orphan
// sweeps, failure cleanup, and detached diff-tool launch.

#include "VCSIntegration/VCSCommandExecutor.h"
#include "VCSExternalDiffScratch.h"

#include "Core/ApplicationPaths.h"
#include "EngineLogCapture.h"
#include "VCSProcessTreeTestSupport.h"
#include "Logger/Logger.h"
#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include "../HangGuard.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace GameEngine
{
namespace
{
namespace ExternalDiffTestDetail
{

#if defined(_WIN32)
constexpr const char* kProbeName = "DetachedStartProbe.exe";
#else
constexpr const char* kProbeName = "DetachedStartProbe";
#endif
constexpr const char* kMarkFile = "detached-start-mark.txt";
constexpr const char* kLiveLogProbe = "VCSExternalDiffTests: log capture is live";

std::string ReadBinaryFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::filesystem::path CopyProbe(const std::filesystem::path& folder)
{
    std::filesystem::create_directories(folder);
    const std::filesystem::path source = Platform::GetExecutablePath().parent_path() / kProbeName;
    const std::filesystem::path copy = folder / kProbeName;
    std::filesystem::copy_file(source, copy);
    return copy;
}

bool WaitForMark(const std::filesystem::path& folder)
{
    const auto deadline = std::chrono::steady_clock::now() + Tests::kHangGuard;
    for (;;)
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(folder / kMarkFile, ec))
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

std::vector<std::string> ReadMarkLines(const std::filesystem::path& folder)
{
    const std::string text = ReadBinaryFile(folder / kMarkFile);
    std::vector<std::string> lines;
    for (const std::string_view line : Split(text, '\n'))
    {
        if (!line.empty())
            lines.emplace_back(line);
    }
    return lines;
}

std::optional<Platform::ProcessExitStatus> WaitForExit(Platform::ChildProcess& child)
{
    const auto deadline = std::chrono::steady_clock::now() + Tests::kHangGuard;
    for (;;)
    {
        if (const std::optional<Platform::ProcessExitStatus> status = child.PollExit())
            return status;
        if (std::chrono::steady_clock::now() >= deadline)
            return std::nullopt;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

void WriteTextFile(const std::filesystem::path& path, std::string_view content)
{
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!content.empty())
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::optional<uint64_t> ParseScratchSequence(const std::filesystem::path& scratchPath, std::string_view pidPrefix)
{
    const std::string name = PathToUtf8(scratchPath.filename());
    if (!name.starts_with(pidPrefix))
        return std::nullopt;
    constexpr std::string_view kMarker = "-original_";
    const std::size_t markerPos = name.find(kMarker, pidPrefix.size());
    if (markerPos == std::string::npos)
        return std::nullopt;
    return ParseUnsigned(std::string_view(name).substr(pidPrefix.size(), markerPos - pidPrefix.size()));
}

} // namespace ExternalDiffTestDetail
} // namespace

TEST(VCSExternalDiffTests, WriteExternalDiffOriginalPreservesExactBinaryBytes)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-bin"));
    const std::filesystem::path scratchDir = temp.Path() / "scratch";

    const std::string lfOnly = "first\nsecond\nthird\n";
    const std::string mixedAndNul("line1\nline2\r\n\0binary\xff\n", 22);

    const std::optional<std::filesystem::path> lfPath =
        VCS::WriteExternalDiffOriginal(temp.Path() / "lf.txt", lfOnly, scratchDir);
    ASSERT_TRUE(lfPath.has_value());
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*lfPath), lfOnly);

    const std::optional<std::filesystem::path> binPath =
        VCS::WriteExternalDiffOriginal(temp.Path() / "bin.dat", mixedAndNul, scratchDir);
    ASSERT_TRUE(binPath.has_value());
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*binPath), mixedAndNul);

    const std::optional<std::filesystem::path> emptyPath =
        VCS::WriteExternalDiffOriginal(temp.Path() / "empty.txt", "", scratchDir);
    ASSERT_TRUE(emptyPath.has_value());
    EXPECT_TRUE(std::filesystem::exists(*emptyPath));
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*emptyPath), "");
}

TEST(VCSExternalDiffTests, WriteExternalDiffOriginalAvoidsBasenameCollisionsAndEmptyFilename)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-uniq"));
    const std::filesystem::path scratchDir = temp.Path() / "scratch";

    const std::optional<std::filesystem::path> first =
        VCS::WriteExternalDiffOriginal(temp.Path() / "a" / "config.txt", "first\n", scratchDir);
    const std::optional<std::filesystem::path> second =
        VCS::WriteExternalDiffOriginal(temp.Path() / "b" / "config.txt", "second\n", scratchDir);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(*first, *second);
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*first), "first\n");
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*second), "second\n");

    const std::optional<std::filesystem::path> fallbackEmpty =
        VCS::WriteExternalDiffOriginal(temp.Path() / "folder" / "", "dir-content\n", scratchDir);
    ASSERT_TRUE(fallbackEmpty.has_value());
    EXPECT_TRUE(PathToUtf8(fallbackEmpty->filename()).ends_with("-original_file"));
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*fallbackEmpty), "dir-content\n");

    const std::optional<std::filesystem::path> fallbackDot =
        VCS::WriteExternalDiffOriginal(std::filesystem::path("."), "dot-content\n", scratchDir);
    ASSERT_TRUE(fallbackDot.has_value());
    EXPECT_TRUE(PathToUtf8(fallbackDot->filename()).ends_with("-original_file"));
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*fallbackDot), "dot-content\n");

    const std::optional<std::filesystem::path> fallbackDotDot =
        VCS::WriteExternalDiffOriginal(std::filesystem::path(".."), "dotdot-content\n", scratchDir);
    ASSERT_TRUE(fallbackDotDot.has_value());
    EXPECT_TRUE(PathToUtf8(fallbackDotDot->filename()).ends_with("-original_file"));
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*fallbackDotDot), "dotdot-content\n");
}

TEST(VCSExternalDiffTests, WriteExternalDiffOriginalPreservesNonAsciiFilename)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-utf8"));
    const std::filesystem::path scratchDir = temp.Path() / "scratch";

    // Hebrew and CJK letters: no single Windows ANSI code page holds both.
    const std::string nonAsciiName = "\xD7\x90\xD7\x91\xE6\xBC\xA2\xE5\xAD\x97.scene";
    const std::filesystem::path workingFile = temp.Path() / PathFromUtf8(nonAsciiName);

    const std::optional<std::filesystem::path> scratchPath =
        VCS::WriteExternalDiffOriginal(workingFile, "scene-data\n", scratchDir);
    ASSERT_TRUE(scratchPath.has_value());
    EXPECT_TRUE(std::filesystem::is_regular_file(*scratchPath));
    EXPECT_TRUE(PathToUtf8(scratchPath->filename()).ends_with("-original_" + nonAsciiName));
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*scratchPath), "scene-data\n");
}

TEST(VCSExternalDiffTests, SweepOrphanedExternalDiffFilesRemovesOnlyDeadProcessScratchFiles)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-sweep"));
    const std::filesystem::path scratchDir = temp.Path() / "scratch";
    std::filesystem::create_directories(scratchDir);

    const std::filesystem::path deadProbe = ExternalDiffTestDetail::CopyProbe(temp.Path() / "dead-probe");

    // Start the lingering child first so its live PID cannot reuse the exited child's PID on Windows.
    const std::filesystem::path streamProbe = VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(streamProbe.empty());
    ASSERT_TRUE(std::filesystem::exists(streamProbe));
    Platform::ChildProcess liveChild =
        Platform::ChildProcess::Launch(streamProbe, {"linger", "30000"}, streamProbe.parent_path());
    ASSERT_TRUE(liveChild.IsValid());
    const int livePid = liveChild.GetPid();
    ASSERT_GT(livePid, 0);
    ASSERT_NE(static_cast<uint64_t>(livePid), Platform::GetCurrentProcessId());
    struct ReapLiveChild
    {
        Platform::ChildProcess& Child;
        ~ReapLiveChild()
        {
            if (!Child.IsValid())
                return;
            const int pid = Child.GetPid();
            if (pid > 0)
            {
#if defined(_WIN32)
                if (HANDLE handle = ::OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid)))
                {
                    ::TerminateProcess(handle, 1);
                    ::CloseHandle(handle);
                }
#else
                ::kill(static_cast<pid_t>(pid), SIGKILL);
#endif
            }
            (void)ExternalDiffTestDetail::WaitForExit(Child);
        }
    } reapGuard{liveChild};
    ASSERT_TRUE(Platform::IsProcessRunning(livePid));

    // Launch and reap a short-lived probe while liveChild is active to obtain a guaranteed-exited PID.
    Platform::ChildProcess shortChild = Platform::ChildProcess::Launch(deadProbe, {}, deadProbe.parent_path());
    ASSERT_TRUE(shortChild.IsValid());
    const int deadPid = shortChild.GetPid();
    ASSERT_GT(deadPid, 0);
    ASSERT_NE(deadPid, livePid);
    ASSERT_TRUE(ExternalDiffTestDetail::WaitForExit(shortChild).has_value());
    ASSERT_FALSE(Platform::IsProcessRunning(deadPid));

    const std::string deadPrefix = std::to_string(deadPid);
    const std::filesystem::path deadFileAscii = scratchDir / (deadPrefix + "-1-original_old.txt");
    const std::filesystem::path deadFileUtf8 =
        scratchDir / PathFromUtf8(deadPrefix + "-2-original_\xD7\x90\xE6\xBC\xA2.txt");
    const std::filesystem::path liveOtherFile = scratchDir / (std::to_string(livePid) + "-1-original_live.txt");
    const std::optional<std::filesystem::path> selfFile =
        VCS::WriteExternalDiffOriginal(temp.Path() / "self.txt", "self\n", scratchDir);
    ASSERT_TRUE(selfFile.has_value());

    const std::filesystem::path unrelated = scratchDir / "notes.txt";
    const std::filesystem::path noPidPrefix = scratchDir / "original_config.txt";
    const std::filesystem::path zeroPid = scratchDir / "0-1-original_zero.txt";
    const std::filesystem::path badPid = scratchDir / "abc-1-original_bad.txt";
    const std::filesystem::path badSeq = scratchDir / (deadPrefix + "-xyz-original_badseq.txt");
    const std::filesystem::path emptyName = scratchDir / (deadPrefix + "-1-original_");
    const std::filesystem::path overflowPid = scratchDir / "999999999999999-1-original_big.txt";
    const std::filesystem::path deadSubdir = scratchDir / (deadPrefix + "-9-original_dir.txt");

    ExternalDiffTestDetail::WriteTextFile(deadFileAscii, "orphan\n");
    ExternalDiffTestDetail::WriteTextFile(deadFileUtf8, "orphan-utf8\n");
    ExternalDiffTestDetail::WriteTextFile(liveOtherFile, "live\n");
    ExternalDiffTestDetail::WriteTextFile(unrelated, "keep\n");
    ExternalDiffTestDetail::WriteTextFile(noPidPrefix, "keep\n");
    ExternalDiffTestDetail::WriteTextFile(zeroPid, "keep\n");
    ExternalDiffTestDetail::WriteTextFile(badPid, "keep\n");
    ExternalDiffTestDetail::WriteTextFile(badSeq, "keep\n");
    ExternalDiffTestDetail::WriteTextFile(emptyName, "keep\n");
    ExternalDiffTestDetail::WriteTextFile(overflowPid, "keep\n");
    std::filesystem::create_directories(deadSubdir);

#if !defined(_WIN32)
    const std::filesystem::path sentinel = temp.Path() / "sentinel.txt";
    ExternalDiffTestDetail::WriteTextFile(sentinel, "sentinel\n");
    const std::filesystem::path deadSymlink = scratchDir / (deadPrefix + "-10-original_link.txt");
    std::filesystem::create_symlink(sentinel, deadSymlink);
#endif

    const std::size_t removed = VCS::SweepOrphanedExternalDiffFiles(scratchDir);
    EXPECT_EQ(removed, 2u);

    EXPECT_FALSE(std::filesystem::exists(deadFileAscii));
    EXPECT_FALSE(std::filesystem::exists(deadFileUtf8));
    EXPECT_TRUE(std::filesystem::exists(*selfFile));
    EXPECT_TRUE(std::filesystem::exists(liveOtherFile));
    EXPECT_TRUE(std::filesystem::exists(unrelated));
    EXPECT_TRUE(std::filesystem::exists(noPidPrefix));
    EXPECT_TRUE(std::filesystem::exists(zeroPid));
    EXPECT_TRUE(std::filesystem::exists(badPid));
    EXPECT_TRUE(std::filesystem::exists(badSeq));
    EXPECT_TRUE(std::filesystem::exists(emptyName));
    EXPECT_TRUE(std::filesystem::exists(overflowPid));
    EXPECT_TRUE(std::filesystem::is_directory(deadSubdir));
#if !defined(_WIN32)
    EXPECT_TRUE(std::filesystem::is_symlink(deadSymlink));
    EXPECT_TRUE(std::filesystem::exists(sentinel));
#endif

    // Verify WriteExternalDiffOriginal triggers an automatic sweep for dead orphans.
    ExternalDiffTestDetail::WriteTextFile(deadFileAscii, "orphan-again\n");
    const std::optional<std::filesystem::path> nextFile =
        VCS::WriteExternalDiffOriginal(temp.Path() / "next.txt", "next\n", scratchDir);
    ASSERT_TRUE(nextFile.has_value());
    EXPECT_FALSE(std::filesystem::exists(deadFileAscii));
    EXPECT_TRUE(std::filesystem::exists(*nextFile));
}

TEST(VCSExternalDiffTests, FailedWriteReturnsNulloptAndFalseAndLogsWarning)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-failwrite"));
    const std::filesystem::path fileBlockingDir = temp.Path() / "not-a-directory";
    ExternalDiffTestDetail::WriteTextFile(fileBlockingDir, "blocker\n");

    std::vector<std::string> warnings;
    std::optional<std::filesystem::path> writeResult;
    bool openResult = true;
    {
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", ExternalDiffTestDetail::kLiveLogProbe);
        writeResult = VCS::WriteExternalDiffOriginal(temp.Path() / "a.txt", "data\n", fileBlockingDir);
        openResult = VCS::OpenExternalDiff(temp.Path() / "tool", temp.Path() / "a.txt", "data\n", fileBlockingDir);
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(warnings, ExternalDiffTestDetail::kLiveLogProbe), 1u);
    EXPECT_FALSE(writeResult.has_value());
    EXPECT_FALSE(openResult);
    EXPECT_GE(TestLog::CountLinesContaining(warnings, "VCS OpenDiff:"), 2u);
    EXPECT_GE(TestLog::CountLinesContaining(warnings, "check permissions"), 2u);
}

TEST(VCSExternalDiffTests, OpenExternalDiffRemovesScratchFileWhenLaunchFails)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-faillaunch"));
    const std::filesystem::path scratchDir = temp.Path() / "scratch";
    const std::filesystem::path workingFile = temp.Path() / "work.txt";
    ExternalDiffTestDetail::WriteTextFile(workingFile, "working\n");
    const std::filesystem::path missingTool = temp.Path() / "nonexistent-diff-tool";

    std::vector<std::string> warnings;
    bool openResult = true;
    {
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", ExternalDiffTestDetail::kLiveLogProbe);
        openResult = VCS::OpenExternalDiff(missingTool, workingFile, "original\n", scratchDir);
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(warnings, ExternalDiffTestDetail::kLiveLogProbe), 1u);
    EXPECT_FALSE(openResult);
    EXPECT_GE(
        TestLog::CountLinesContaining(warnings, "check the external diff tool path in Version Control settings"), 1u);

    ASSERT_TRUE(std::filesystem::is_directory(scratchDir));
    std::size_t remainingEntries = 0;
    for (const auto& entry : std::filesystem::directory_iterator(scratchDir))
    {
        (void)entry;
        ++remainingEntries;
    }
    EXPECT_EQ(remainingEntries, 0u);
}

TEST(VCSExternalDiffTests, OpenExternalDiffLaunchesToolWithScratchAndWorkingFilePaths)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-launch"));
    const std::filesystem::path scratchDir = temp.Path() / "scratch";
    const std::filesystem::path workingFile = temp.Path() / "work.txt";
    ExternalDiffTestDetail::WriteTextFile(workingFile, "working\n");
    const std::filesystem::path toolDir = temp.Path() / "probe";
    const std::filesystem::path tool = ExternalDiffTestDetail::CopyProbe(toolDir);

    constexpr std::string_view kOriginal = "orig-1\norig-2\n";
    ASSERT_TRUE(VCS::OpenExternalDiff(tool, workingFile, kOriginal, scratchDir));
    ASSERT_TRUE(ExternalDiffTestDetail::WaitForMark(toolDir));

    const std::vector<std::string> lines = ExternalDiffTestDetail::ReadMarkLines(toolDir);
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[0], "2");
    EXPECT_EQ(lines[2], PathToNativeUtf8(workingFile));

    const std::filesystem::path scratchPath = PathFromUtf8(lines[1]);
    EXPECT_EQ(scratchPath.parent_path().lexically_normal(), scratchDir.lexically_normal());
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(scratchPath), kOriginal);
}

TEST(VCSExternalDiffTests, DefaultExternalDiffScratchDirectoryLivesUnderUserCache)
{
    const std::filesystem::path expected =
        (ApplicationPaths::GetUserCacheDirectory() / "GameEngine" / "VcsDiff").lexically_normal();
    EXPECT_EQ(VCS::DefaultExternalDiffScratchDirectory(), expected);
}

TEST(VCSExternalDiffTests, WriteExternalDiffOriginalDoesNotFollowSymlinkOrOverwriteExistingFile)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-excl"));
    const std::filesystem::path scratchDir = temp.Path() / "scratch";

    // Probe one write to learn the current sequence number regardless of test order.
    const std::optional<std::filesystem::path> probePath =
        VCS::WriteExternalDiffOriginal(temp.Path() / "probe.txt", "probe\n", scratchDir);
    ASSERT_TRUE(probePath.has_value());

#if !defined(_WIN32)
    // Newly created scratch directory and scratch file restrict access to the owning user.
    const std::filesystem::perms dirPerms = std::filesystem::symlink_status(scratchDir).permissions();
    EXPECT_EQ(dirPerms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all),
              std::filesystem::perms::none);
    const std::filesystem::perms filePerms = std::filesystem::symlink_status(*probePath).permissions();
    EXPECT_EQ(filePerms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all |
                           std::filesystem::perms::owner_exec),
              std::filesystem::perms::none);
#endif

    const std::string pidPrefix = std::to_string(Platform::GetCurrentProcessId()) + "-";
    const std::optional<uint64_t> probeSeq = ExternalDiffTestDetail::ParseScratchSequence(*probePath, pidPrefix);
    ASSERT_TRUE(probeSeq.has_value());

    // Pre-existing regular file at the next predicted name must never be overwritten.
    const std::filesystem::path existingFile =
        scratchDir / (pidPrefix + std::to_string(*probeSeq + 1) + "-original_existing.txt");
    ExternalDiffTestDetail::WriteTextFile(existingFile, "keep-existing\n");

    const std::optional<std::filesystem::path> afterExisting =
        VCS::WriteExternalDiffOriginal(temp.Path() / "existing.txt", "fresh-existing\n", scratchDir);
    ASSERT_TRUE(afterExisting.has_value());
    EXPECT_NE(afterExisting->lexically_normal(), existingFile.lexically_normal());
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(existingFile), "keep-existing\n");
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*afterExisting), "fresh-existing\n");

#if !defined(_WIN32)
    const std::optional<uint64_t> afterSeq = ExternalDiffTestDetail::ParseScratchSequence(*afterExisting, pidPrefix);
    ASSERT_TRUE(afterSeq.has_value());

    const std::filesystem::path sentinel = temp.Path() / "sentinel.txt";
    ExternalDiffTestDetail::WriteTextFile(sentinel, "sentinel-untouched\n");
    const std::filesystem::path plantedLink =
        scratchDir / (pidPrefix + std::to_string(*afterSeq + 1) + "-original_target.txt");
    std::filesystem::create_symlink(sentinel, plantedLink);

    const std::optional<std::filesystem::path> afterLink =
        VCS::WriteExternalDiffOriginal(temp.Path() / "target.txt", "attacker-payload\n", scratchDir);
    ASSERT_TRUE(afterLink.has_value());
    EXPECT_NE(afterLink->lexically_normal(), plantedLink.lexically_normal());
    EXPECT_TRUE(std::filesystem::is_symlink(plantedLink));
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(sentinel), "sentinel-untouched\n");
    EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(*afterLink), "attacker-payload\n");

    // A symbolic link planted as the scratch directory itself is refused.
    const std::filesystem::path realDir = temp.Path() / "real-target-dir";
    std::filesystem::create_directories(realDir);
    const std::filesystem::path symlinkDir = temp.Path() / "symlink-scratch";
    std::filesystem::create_symlink(realDir, symlinkDir);

    std::vector<std::string> dirWarnings;
    std::optional<std::filesystem::path> symlinkDirResult;
    {
        const TestLog::ScopedEngineLogCapture capture(&dirWarnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", ExternalDiffTestDetail::kLiveLogProbe);
        symlinkDirResult = VCS::WriteExternalDiffOriginal(temp.Path() / "x.txt", "data\n", symlinkDir);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(dirWarnings, ExternalDiffTestDetail::kLiveLogProbe), 1u);
    EXPECT_FALSE(symlinkDirResult.has_value());
    EXPECT_GE(TestLog::CountLinesContaining(dirWarnings, "check permissions"), 1u);
#endif
}

TEST(VCSExternalDiffTests, WriteExternalDiffOriginalFailsCleanlyWhenCollisionRetriesExhaust)
{
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("vcs-ext-diff-exhaust"));
    const std::filesystem::path scratchDir = temp.Path() / "scratch";

    const std::optional<std::filesystem::path> probePath =
        VCS::WriteExternalDiffOriginal(temp.Path() / "probe.txt", "probe\n", scratchDir);
    ASSERT_TRUE(probePath.has_value());

    const std::string pidPrefix = std::to_string(Platform::GetCurrentProcessId()) + "-";
    const std::optional<uint64_t> probeSeq = ExternalDiffTestDetail::ParseScratchSequence(*probePath, pidPrefix);
    ASSERT_TRUE(probeSeq.has_value());

    constexpr int kCollisionCount = 64;
    std::vector<std::filesystem::path> blockers;
    blockers.reserve(kCollisionCount);
    for (int i = 1; i <= kCollisionCount; ++i)
    {
        const std::filesystem::path blocker =
            scratchDir / (pidPrefix + std::to_string(*probeSeq + static_cast<uint64_t>(i)) + "-original_busy.txt");
        ExternalDiffTestDetail::WriteTextFile(blocker, "blocker\n");
        blockers.push_back(blocker);
    }

    std::vector<std::string> warnings;
    std::optional<std::filesystem::path> exhausted;
    {
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", ExternalDiffTestDetail::kLiveLogProbe);
        exhausted = VCS::WriteExternalDiffOriginal(temp.Path() / "busy.txt", "new-bytes\n", scratchDir);
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(warnings, ExternalDiffTestDetail::kLiveLogProbe), 1u);
    EXPECT_FALSE(exhausted.has_value());
    EXPECT_GE(TestLog::CountLinesContaining(warnings, "remove stale files"), 1u);
    for (const std::filesystem::path& blocker : blockers)
        EXPECT_EQ(ExternalDiffTestDetail::ReadBinaryFile(blocker), "blocker\n");
}

} // namespace GameEngine
