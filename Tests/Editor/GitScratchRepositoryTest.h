#pragma once

// A fixture for tests of GitIntegration against a scratch repository and the git executable. The repository holds
// one commit with Main.scene and the empty Empty.txt. Git reads no user or system configuration here.

#include "GitCommandExecutor.h"
#include "GitIntegration.h"
#include "LogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/PathUtils.h"
#include "VCSIntegration/VCSStatusPollHost.h"

#include "../TestEnvVar.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{

class GitScratchRepositoryTest : public ::testing::Test
{
protected:
    static constexpr std::string_view kTrackedText = "[scene name=\"Main\" version=1]\n";
    static constexpr std::string_view kLiveProbe = "GitScratchRepositoryTest: the capture is live";

    void SetUp() override
    {
        m_Git = GitCommandExecutor::FindGitExecutable();
        if (m_Git.empty())
            GTEST_SKIP() << "these tests run the git executable; install git or put it on PATH";

        std::ofstream(GlobalConfig()).flush();
        m_NoSystemConfig.emplace("GIT_CONFIG_NOSYSTEM", "1");
        m_GlobalConfig.emplace("GIT_CONFIG_GLOBAL", PathToUtf8(GlobalConfig()));

        std::filesystem::create_directories(Project());
        ASSERT_TRUE(RunGit({"init", "-q"}));
        std::ofstream(Tracked(), std::ios::binary) << kTrackedText;
        std::ofstream(EmptyTracked(), std::ios::binary).flush();
        ASSERT_TRUE(RunGit({"add", "."}));
        ASSERT_TRUE(Commit());
    }

    void TearDown() override
    {
        if (m_Git.empty())
            return;
        GitIntegration::GetInstance().Shutdown();
    }

    bool RunGit(const std::vector<std::string>& args) const
    {
        return GitCommandExecutor::Execute(m_Git, Project(), args, true).success;
    }

    bool Commit() const
    {
        return RunGit({"-c", "user.name=Test", "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false",
                       "commit", "-q", "--no-verify", "-m", "first"});
    }

    // The warnings that `read` logs. Fails the test when the capture does not see a line of its own.
    std::vector<std::string> WarningsOf(const std::function<void()>& read) const
    {
        std::vector<std::string> warnings;
        {
            const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
            Logger::Log::Warning("{}", kLiveProbe);
            read();
        }
        const auto probe = std::find(warnings.begin(), warnings.end(), kLiveProbe);
        EXPECT_NE(probe, warnings.end()) << "the capture saw nothing";
        if (probe != warnings.end())
            warnings.erase(probe);
        return warnings;
    }

    std::filesystem::path GlobalConfig() const { return m_Temp.Path() / "global.gitconfig"; }
    std::filesystem::path Project() const { return m_Temp.Path() / "Project"; }
    std::filesystem::path Tracked() const { return Project() / "Main.scene"; }
    std::filesystem::path EmptyTracked() const { return Project() / "Empty.txt"; }

    std::filesystem::path m_Git;
    TestUtils::ScopedTempDir m_Temp{TestUtils::MakeUniqueTempDirectory("ge_git_scratch")};
    std::optional<Testing::ScopedEnvVar> m_NoSystemConfig;
    std::optional<Testing::ScopedEnvVar> m_GlobalConfig;
    // No workers: each poll runs on the test thread, inside Initialize or PollWhenDue.
    JobSystem::WorkStealingThreadPool m_Pool{0};
    // After the pool, so it is destroyed first; TearDown stops the poller before either.
    VCSStatusPollHost m_StatusPolls{m_Pool};
};

} // namespace GameEngine
