// GitIntegration against scratch repositories and the git executable: path arguments, the status
// poll, the detection of the repository and the log. Git reads no user or system configuration here.

#include "GitScratchRepositoryTest.h"
#include "VCSExternalDiffScratch.h"
#include "Core/ApplicationPaths.h"
#include "Platform/Shell.h"
#include "Types/StringUtils.h"

#include "../HangGuard.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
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

class GitIntegrationTests : public GitScratchRepositoryTest
{
protected:
    // The paths that the index holds, as `git ls-files -z` writes them: UTF-8 with '/', never quoted.
    std::vector<std::string> IndexPaths() const
    {
        const GitCommandExecutor::Result listed = GitCommandExecutor::Execute(m_Git, Project(), {"ls-files", "-z"}, true);
        EXPECT_TRUE(listed.success) << listed.error;
        std::vector<std::string> paths;
        for (const std::string_view path : Split(listed.output, '\0'))
        {
            if (!path.empty())
                paths.emplace_back(path);
        }
        return paths;
    }

    bool IndexHolds(std::string_view path) const
    {
        const std::vector<std::string> paths = IndexPaths();
        return std::find(paths.begin(), paths.end(), path) != paths.end();
    }

    static std::string ReadFileText(const std::filesystem::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    void ChangeBothTrackedFiles() const
    {
        std::ofstream(Tracked(), std::ios::binary | std::ios::app) << "changed\n";
        std::ofstream(EmptyTracked(), std::ios::binary | std::ios::app) << "changed\n";
    }

    // Calls `action` with a file in a sibling folder of the repository (its repository-relative form begins with
    // ".."), with a relative path (its repository-relative form is empty, as for a path on another drive) and with
    // the repository root (git reads "." as every path). Each call must fail and log one warning that names the path.
    void ExpectEachPathOutsideTheRepositoryRefused(const std::function<bool(const std::filesystem::path&)>& action) const
    {
        const std::filesystem::path sibling = m_Temp.Path() / "Sibling";
        std::filesystem::create_directories(sibling);
        std::ofstream(sibling / "x.png", std::ios::binary) << "outside\n";
        for (const std::filesystem::path& outside :
             {sibling / "x.png", std::filesystem::path("NotInTheRepository.png"), Project()})
        {
            const std::string text = PathToUtf8(outside);
            const std::vector<std::string> warnings = WarningsOf([&]() { EXPECT_FALSE(action(outside)) << text; });
            EXPECT_EQ(warnings.size(), 1u) << text;
            if (!warnings.empty())
                EXPECT_NE(warnings[0].find(text), std::string::npos) << warnings[0];
        }
    }
};

// Hebrew and CJK letters in UTF-8: no ANSI code page of Windows except UTF-8 (65001) holds both.
constexpr std::string_view kNameOutsideTheCodePage = "\xD7\x90\xD7\x91\xE6\x97\xA5\xE6\x9C\xAC.scene";

} // namespace

TEST_F(GitIntegrationTests, AFileWithANameOutsideTheCodePageIsAdded)
{
    const std::filesystem::path file = Project() / PathFromUtf8(kNameOutsideTheCodePage);
    std::ofstream(file, std::ios::binary) << kTrackedText;
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    EXPECT_TRUE(git.Add(file));
    EXPECT_TRUE(IndexHolds(kNameOutsideTheCodePage));
    EXPECT_NO_THROW((void)git.GetFileStatus(file));
}

TEST_F(GitIntegrationTests, AChangedFileWithANameOutsideAsciiReadsModified)
{
    const std::filesystem::path file = Project() / PathFromUtf8(kNameOutsideTheCodePage);
    std::ofstream(file, std::ios::binary) << kTrackedText;
    ASSERT_TRUE(RunGit({"add", "."}));
    ASSERT_TRUE(Commit());
    std::ofstream(file, std::ios::binary | std::ios::app) << "changed\n";
    GitIntegration& git = GitIntegration::GetInstance();
    // The first status poll runs inside Initialize.
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    EXPECT_EQ(git.GetFileStatus(file), VCSFileStatus::Modified);
}

TEST_F(GitIntegrationTests, AFileRenamedAndChangedReadsModifiedAtItsNewPath)
{
    ASSERT_TRUE(RunGit({"mv", "Main.scene", "Renamed Main.scene"}));
    std::ofstream(Project() / "Renamed Main.scene", std::ios::binary | std::ios::app) << "changed\n";
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    EXPECT_EQ(git.GetFileStatus(Project() / "Renamed Main.scene"), VCSFileStatus::Modified);
}

TEST_F(GitIntegrationTests, AFileRenamedWithNoChangeReadsAddedAtItsNewPath)
{
    ASSERT_TRUE(RunGit({"mv", "Main.scene", "Renamed Main.scene"}));
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    EXPECT_EQ(git.GetFileStatus(Project() / "Renamed Main.scene"), VCSFileStatus::Added);
}

TEST_F(GitIntegrationTests, AFileWhoseRepositoryPathBeginsWithADashIsAdded)
{
    // Without "--" before it, git reads the path as an option ("unknown switch").
    const std::filesystem::path file = Project() / "-x.scene";
    std::ofstream(file, std::ios::binary) << kTrackedText;
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    EXPECT_TRUE(git.Add(file));
    EXPECT_TRUE(IndexHolds("-x.scene"));
}

TEST_F(GitIntegrationTests, ARevertOfAFileWhoseNameHoldsBracketsKeepsTheChangeOfAnotherFile)
{
    // As a pattern, "a[1].png" also names a1.png.
    const std::filesystem::path bracketed = Project() / "a[1].png";
    const std::filesystem::path other = Project() / "a1.png";
    std::ofstream(bracketed, std::ios::binary) << "bracketed\n";
    std::ofstream(other, std::ios::binary) << "other\n";
    ASSERT_TRUE(RunGit({"add", "."}));
    ASSERT_TRUE(Commit());
    std::ofstream(bracketed, std::ios::binary | std::ios::app) << "changed\n";
    std::ofstream(other, std::ios::binary | std::ios::app) << "changed\n";
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    EXPECT_TRUE(git.Revert(bracketed));
    EXPECT_EQ(ReadFileText(bracketed), "bracketed\n");
    EXPECT_EQ(ReadFileText(other), "other\nchanged\n");
}

TEST_F(GitIntegrationTests, ARevertOfAPathOutsideTheRepositoryChangesNothing)
{
    ChangeBothTrackedFiles();
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    ExpectEachPathOutsideTheRepositoryRefused([&](const std::filesystem::path& path) { return git.Revert(path); });
    EXPECT_EQ(ReadFileText(Tracked()), std::string(kTrackedText) + "changed\n");
    EXPECT_EQ(ReadFileText(EmptyTracked()), "changed\n");
}

TEST_F(GitIntegrationTests, AnAddOfAPathOutsideTheRepositoryStagesNothing)
{
    ChangeBothTrackedFiles();
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    ExpectEachPathOutsideTheRepositoryRefused([&](const std::filesystem::path& path) { return git.Add(path); });
    // Exit 0 only when the index equals HEAD.
    EXPECT_TRUE(RunGit({"diff", "--cached", "--quiet"}));
}

TEST_F(GitIntegrationTests, AnAddOfAFileWhoseNameHoldsBracketsStagesOnlyThatFile)
{
    // As a pattern, "a[1].png" also names a1.png.
    std::ofstream(Project() / "a[1].png", std::ios::binary) << "bracketed\n";
    std::ofstream(Project() / "a1.png", std::ios::binary) << "other\n";
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    EXPECT_TRUE(git.Add(Project() / "a[1].png"));
    EXPECT_TRUE(IndexHolds("a[1].png"));
    EXPECT_FALSE(IndexHolds("a1.png"));
}

TEST_F(GitIntegrationTests, ARemoveOfAFileWhoseNameHoldsBracketsRemovesOnlyThatFile)
{
    std::ofstream(Project() / "a[1].png", std::ios::binary) << "bracketed\n";
    std::ofstream(Project() / "a1.png", std::ios::binary) << "other\n";
    ASSERT_TRUE(RunGit({"add", "."}));
    ASSERT_TRUE(Commit());
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    EXPECT_TRUE(git.Remove(Project() / "a[1].png"));
    EXPECT_FALSE(IndexHolds("a[1].png"));
    EXPECT_TRUE(IndexHolds("a1.png"));
    EXPECT_TRUE(std::filesystem::exists(Project() / "a1.png"));
}

TEST_F(GitIntegrationTests, ALinkedWorktreeIsARepository)
{
    // A linked worktree, like a submodule, holds a .git file that names the repository, not a .git folder.
    const std::filesystem::path linked = m_Temp.Path() / "Linked";
    ASSERT_TRUE(RunGit({"worktree", "add", "-q", PathToUtf8(linked)}));
    ASSERT_TRUE(std::filesystem::is_regular_file(linked / ".git"));
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(linked, m_StatusPolls, m_Git));
    EXPECT_EQ(git.GetRepositoryRoot(), linked);
    EXPECT_EQ(git.ReadHeadContent(linked / "Main.scene"), std::optional<std::string>(kTrackedText));
}

TEST_F(GitIntegrationTests, TheLogKeepsAnAuthorAndASubjectThatHoldAVerticalBar)
{
    std::ofstream(Tracked(), std::ios::binary | std::ios::app) << "changed\n";
    ASSERT_TRUE(RunGit({"-c", "user.name=Ann | Bee", "-c", "user.email=ann@example.invalid", "-c", "commit.gpgsign=false",
                        "commit", "-q", "--no-verify", "-a", "-m", "second | part"}));
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    const std::vector<VCSLogEntry> log = git.GetLog(Tracked(), 10);
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[0].author, "Ann | Bee");
    EXPECT_EQ(log[0].message, "second | part");
    EXPECT_TRUE(log[0].date.starts_with("20")) << log[0].date;
    EXPECT_EQ(log[1].author, "Test");
    EXPECT_EQ(log[1].message, "first");
}

namespace
{

#if defined(_WIN32)
constexpr const char* kDiffProbeName = "DetachedStartProbe.exe";
#else
constexpr const char* kDiffProbeName = "DetachedStartProbe";
#endif
constexpr const char* kDiffProbeMarkFile = "detached-start-mark.txt";

std::filesystem::path CopyDiffProbe(const std::filesystem::path& folder)
{
    std::filesystem::create_directories(folder);
    const std::filesystem::path source = Platform::GetExecutablePath().parent_path() / kDiffProbeName;
    const std::filesystem::path copy = folder / kDiffProbeName;
    std::filesystem::copy_file(source, copy);
    return copy;
}

bool WaitForProbeMark(const std::filesystem::path& folder)
{
    const auto deadline = std::chrono::steady_clock::now() + Tests::kHangGuard;
    for (;;)
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(folder / kDiffProbeMarkFile, ec))
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

std::vector<std::string> ReadProbeMarkLines(const std::filesystem::path& folder)
{
    std::vector<std::string> lines;
    std::ifstream in(folder / kDiffProbeMarkFile, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    for (const std::string_view line : Split(content, '\n'))
    {
        if (!line.empty())
            lines.emplace_back(line);
    }
    return lines;
}

} // namespace

TEST_F(GitIntegrationTests, OpenDiffWritesUniqueBinaryOriginalsForSameBasenameFiles)
{
    const std::filesystem::path fileA = Project() / "a" / "config.txt";
    const std::filesystem::path fileB = Project() / "b" / "config.txt";
    std::filesystem::create_directories(fileA.parent_path());
    std::filesystem::create_directories(fileB.parent_path());

    constexpr std::string_view kOriginalA = "alpha-line-1\nalpha-line-2\n";
    constexpr std::string_view kOriginalB = "beta-line-1\nbeta-line-2\n";
    std::ofstream(fileA, std::ios::binary) << kOriginalA;
    std::ofstream(fileB, std::ios::binary) << kOriginalB;
    ASSERT_TRUE(RunGit({"add", "."}));
    ASSERT_TRUE(Commit());

    std::ofstream(fileA, std::ios::binary | std::ios::trunc) << "alpha-working\n";
    std::ofstream(fileB, std::ios::binary | std::ios::trunc) << "beta-working\n";

    const std::filesystem::path toolDirA = m_Temp.Path() / "diff-tool-a";
    const std::filesystem::path toolDirB = m_Temp.Path() / "diff-tool-b";
    const std::filesystem::path toolA = CopyDiffProbe(toolDirA);
    const std::filesystem::path toolB = CopyDiffProbe(toolDirB);

    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));

    ASSERT_TRUE(git.OpenDiff(fileA, toolA));
    ASSERT_TRUE(git.OpenDiff(fileB, toolB));
    ASSERT_TRUE(WaitForProbeMark(toolDirA));
    ASSERT_TRUE(WaitForProbeMark(toolDirB));

    const std::vector<std::string> markA = ReadProbeMarkLines(toolDirA);
    const std::vector<std::string> markB = ReadProbeMarkLines(toolDirB);
    ASSERT_EQ(markA.size(), 3u);
    ASSERT_EQ(markB.size(), 3u);
    EXPECT_EQ(markA[0], "2");
    EXPECT_EQ(markB[0], "2");
    EXPECT_EQ(markA[2], PathToNativeUtf8(fileA));
    EXPECT_EQ(markB[2], PathToNativeUtf8(fileB));

    const std::filesystem::path scratchA = PathFromUtf8(markA[1]);
    const std::filesystem::path scratchB = PathFromUtf8(markB[1]);
    struct RemoveOnExit
    {
        std::filesystem::path First;
        std::filesystem::path Second;
        ~RemoveOnExit()
        {
            std::error_code ec;
            if (!First.empty())
                std::filesystem::remove(First, ec);
            if (!Second.empty())
                std::filesystem::remove(Second, ec);
        }
    } cleanup{scratchA, scratchB};

    EXPECT_NE(scratchA, scratchB);
    const std::filesystem::path expectedDir = VCS::DefaultExternalDiffScratchDirectory();
    ASSERT_FALSE(expectedDir.empty());
    EXPECT_EQ(expectedDir, (ApplicationPaths::GetUserCacheDirectory() / "GameEngine" / "VcsDiff").lexically_normal());
    EXPECT_EQ(scratchA.parent_path().lexically_normal(), expectedDir.lexically_normal());
    EXPECT_EQ(scratchB.parent_path().lexically_normal(), expectedDir.lexically_normal());
    EXPECT_EQ(ReadFileText(scratchA), kOriginalA);
    EXPECT_EQ(ReadFileText(scratchB), kOriginalB);
}

} // namespace GameEngine
