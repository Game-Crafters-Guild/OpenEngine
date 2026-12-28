// The git integration against a scratch repository and the git executable: the
// status poll tells whether HEAD has a commit, a base read on a branch with no
// commit starts no process, and a path under a folder line takes its status.

#include "GitCommandExecutor.h"
#include "GitIntegration.h"
#include "LogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "VCSIntegration/VCSStatusPollHost.h"

#include "../HangGuard.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace
{

constexpr std::string_view kSceneHeader = "[scene name=\"Main\" version=1]";

class GitUnbornHeadTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Git = GitCommandExecutor::FindGitExecutable();
        if (m_Git.empty())
            GTEST_SKIP() << "these tests run the git executable; install git or put it on PATH";

        m_Root = std::filesystem::temp_directory_path() / "ge_git_unborn_head_tests";
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root / "Assets" / "Scenes");
        std::filesystem::create_directories(m_Root / "Ignored");
        std::filesystem::create_directories(m_Root / "Assets" / "Cache");
        ASSERT_TRUE(RunGit({"init", "-q"}));
        std::ofstream(Scene()) << kSceneHeader << "\n";
        std::ofstream(m_Root / ".gitignore") << "Ignored/\nAssets/Cache/\n";
        std::ofstream(m_Root / "Ignored" / "Cache.txt") << "cache\n";
        std::ofstream(m_Root / "Assets" / "Cache" / "Cache.txt") << "cache\n";

        GitIntegration& git = GitIntegration::GetInstance();
        // Every poll reads the ignored set, so a test does not wait for its cadence.
        git.SetIgnoredRefreshRatio(1);
        // Set before Initialize: the first poll reads the callback.
        git.SetStatusChangedCallback([this]()
        {
            std::lock_guard<std::mutex> lock(m_PollMutex);
            ++m_Polls;
            m_PollDone.notify_all();
        });
    }

    void TearDown() override
    {
        if (m_Git.empty())
            return;
        GitIntegration::GetInstance().Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    bool RunGit(const std::vector<std::string>& args) const
    {
        return GitCommandExecutor::Execute(m_Git, m_Root, args, true).success;
    }

    bool CommitAll() const
    {
        return RunGit({"add", "."}) &&
               RunGit({"-c", "user.name=Test", "-c", "user.email=test@example.com", "-c", "commit.gpgsign=false",
                       "commit", "-q", "--no-verify", "-m", "first"});
    }

    int PollCount()
    {
        std::lock_guard<std::mutex> lock(m_PollMutex);
        return m_Polls;
    }

    // True when a poll after the first `after` polls leaves `done` true.
    bool WaitForPoll(int after, const std::function<bool()>& done)
    {
        std::unique_lock<std::mutex> lock(m_PollMutex);
        return m_PollDone.wait_for(lock, Tests::kHangGuard,
                                   [this, after, &done]() { return m_Polls > after && done(); });
    }

    std::filesystem::path Scene() const { return m_Root / "Assets" / "Scenes" / "Main.scene"; }

    std::filesystem::path m_Git;
    std::filesystem::path m_Root;
    std::mutex m_PollMutex;
    std::condition_variable m_PollDone;
    int m_Polls = 0;
    // No workers: each poll runs on the test thread, inside Initialize or PollWhenDue.
    JobSystem::WorkStealingThreadPool m_Pool{0};
    // After the pool, so it is destroyed first; TearDown stops the poller before either.
    VCSStatusPollHost m_StatusPolls{m_Pool};
};

} // namespace

TEST_F(GitUnbornHeadTests, ABranchWithNoCommitHasNoBaseUntilTheFirstCommit)
{
    GitIntegration& git = GitIntegration::GetInstance();
    EXPECT_FALSE(git.IsHeadUnborn()) << "nothing is known before the first poll";

    ASSERT_TRUE(git.Initialize(m_Root, m_StatusPolls, m_Git));
    ASSERT_TRUE(WaitForPoll(0, []() { return true; }));
    EXPECT_TRUE(git.IsHeadUnborn());
    // A git show would fail here and log a warning; no warning means no process.
    constexpr std::string_view kLiveProbe = "GitUnbornHeadTests: the capture is live";
    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", kLiveProbe);
        EXPECT_FALSE(git.ReadHeadContent(Scene()).has_value());
    }
    ASSERT_NE(std::find(warnings.begin(), warnings.end(), kLiveProbe), warnings.end()) << "the capture saw nothing";
    EXPECT_TRUE(std::none_of(warnings.begin(), warnings.end(),
                             [](const std::string& line) { return line.find("show failed") != std::string::npos; }))
        << "a branch with no commit starts no git show";

    ASSERT_TRUE(CommitAll());
    const int pollsBeforeCommitSeen = PollCount();
    git.RefreshStatus();
    // A wake polls at the next tick.
    m_StatusPolls.PollWhenDue(std::chrono::steady_clock::now());
    EXPECT_TRUE(WaitForPoll(pollsBeforeCommitSeen, [&git]() { return !git.IsHeadUnborn(); }))
        << "the first commit gives HEAD a commit";
    const std::optional<std::string> base = git.ReadHeadContent(Scene());
    ASSERT_TRUE(base.has_value()) << "HEAD holds the committed scene";
    EXPECT_NE(base->find(kSceneHeader), std::string::npos) << "the base is the committed scene";
}

TEST_F(GitUnbornHeadTests, APathUnderAFolderLineTakesTheFolderStatus)
{
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(m_Root, m_StatusPolls, m_Git));
    ASSERT_TRUE(WaitForPoll(0, []() { return true; }));
    EXPECT_EQ(git.GetFileStatus(Scene()), VCSFileStatus::Unversioned) << "git writes the folder as \"?? Assets/\"";
    EXPECT_EQ(git.GetFileStatus(m_Root / "Ignored" / "Cache.txt"), VCSFileStatus::Ignored)
        << "git writes the folder as \"!! Ignored/\"";
    EXPECT_EQ(git.GetFileStatus(m_Root / "Assets"), VCSFileStatus::Unversioned) << "the folder that the line names";
    EXPECT_EQ(git.GetFileStatus(m_Root / "Ignored"), VCSFileStatus::Ignored) << "the folder that the line names";
    EXPECT_EQ(git.GetFileStatus(m_Root / "Assets" / "Cache"), VCSFileStatus::Ignored)
        << "\"!! Assets/Cache/\" inside \"?? Assets/\": the innermost line wins";
    EXPECT_EQ(git.GetFileStatus(m_Root / "Assets" / "Cache" / "Cache.txt"), VCSFileStatus::Ignored)
        << "\"!! Assets/Cache/\" inside \"?? Assets/\": the innermost line wins";

    ASSERT_TRUE(CommitAll());
    const int pollsBeforeCommitSeen = PollCount();
    git.RefreshStatus();
    // A wake polls at the next tick.
    m_StatusPolls.PollWhenDue(std::chrono::steady_clock::now());
    EXPECT_TRUE(WaitForPoll(pollsBeforeCommitSeen,
                            [this, &git]() { return git.GetFileStatus(Scene()) == VCSFileStatus::Clean; }))
        << "the first commit moves the scene from Unversioned to Clean";
}

} // namespace GameEngine
