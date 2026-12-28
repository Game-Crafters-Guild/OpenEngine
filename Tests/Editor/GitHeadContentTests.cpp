// GitIntegration::ReadHeadContent against scratch repositories and the git executable: a file
// that HEAD does not hold has no original and logs nothing, an empty file at HEAD is an empty
// original, and a failed read warns once. Git reads no user or system configuration here.

#include "GitScratchRepositoryTest.h"

#include "VCSIntegration/VCSOperationHelpers.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{
namespace
{

class GitHeadContentTests : public GitScratchRepositoryTest
{
};

} // namespace

TEST_F(GitHeadContentTests, ATrackedFileGivesItsContent)
{
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    std::optional<std::string> original;
    EXPECT_TRUE(WarningsOf([&]() { original = git.ReadHeadContent(Tracked()); }).empty());
    EXPECT_EQ(original, std::optional<std::string>(kTrackedText));
}

// The scene diff cancels a read when the scene switches; a warning would tell the user to repair the repository.
TEST_F(GitHeadContentTests, ACancelledReadHasNoOriginalAndNoWarning)
{
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    std::atomic<bool> cancel{false};
    std::optional<std::string> original;
    EXPECT_TRUE(WarningsOf([&]()
                           {
                               (void)VCS::RunRemoteCommand(cancel, [&]()
                                                           {
                                                               cancel = true;
                                                               original = git.ReadHeadContent(Tracked());
                                                               return original.has_value();
                                                           });
                           })
                    .empty());
    EXPECT_EQ(original, std::nullopt);
}

TEST_F(GitHeadContentTests, AFileInAFolderWithASpaceGivesItsContent)
{
    // git matches `HEAD:<path>` only with forward slashes; a wrong form would read as "not in HEAD".
    const std::filesystem::path nested = Project() / "Assets" / "My Scenes" / "Nested.scene";
    std::filesystem::create_directories(nested.parent_path());
    std::ofstream(nested, std::ios::binary) << kTrackedText;
    ASSERT_TRUE(RunGit({"add", "Assets"}));
    ASSERT_TRUE(Commit());
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    std::optional<std::string> original;
    EXPECT_TRUE(WarningsOf([&]() { original = git.ReadHeadContent(nested); }).empty());
    EXPECT_EQ(original, std::optional<std::string>(kTrackedText));
}

TEST_F(GitHeadContentTests, AnEmptyTrackedFileIsAnEmptyOriginal)
{
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    std::optional<std::string> original;
    EXPECT_TRUE(WarningsOf([&]() { original = git.ReadHeadContent(EmptyTracked()); }).empty());
    EXPECT_EQ(original, std::optional<std::string>(std::string{})) << "HEAD holds the file, and it is empty";
}

TEST_F(GitHeadContentTests, AnUntrackedFileHasNoOriginalAndNoWarning)
{
    const std::filesystem::path untracked = Project() / "New.scene";
    std::ofstream(untracked) << kTrackedText;
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    std::optional<std::string> original = std::string{};
    EXPECT_TRUE(WarningsOf([&]() { original = git.ReadHeadContent(untracked); }).empty());
    EXPECT_FALSE(original.has_value());
}

TEST_F(GitHeadContentTests, AStagedNewFileHasNoOriginalAndNoWarning)
{
    const std::filesystem::path staged = Project() / "Staged.scene";
    std::ofstream(staged) << kTrackedText;
    ASSERT_TRUE(RunGit({"add", "Staged.scene"}));
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    std::optional<std::string> original = std::string{};
    EXPECT_TRUE(WarningsOf([&]() { original = git.ReadHeadContent(staged); }).empty());
    EXPECT_FALSE(original.has_value());
}

TEST_F(GitHeadContentTests, ABranchWithNoCommitThatNoPollHasSeenHasNoOriginalAndNoWarning)
{
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    ASSERT_FALSE(git.IsHeadUnborn());
    // HEAD now names a branch with no commit, and no poll has run since.
    ASSERT_TRUE(RunGit({"checkout", "-q", "--orphan", "fresh"}));
    std::optional<std::string> original = std::string{};
    EXPECT_TRUE(WarningsOf([&]() { original = git.ReadHeadContent(Tracked()); }).empty());
    EXPECT_FALSE(original.has_value());
}

TEST_F(GitHeadContentTests, AProjectWithNoRepositoryHasNoOriginalAndNoWarning)
{
    const std::filesystem::path noRepository = m_Temp.Path() / "NoRepository";
    std::filesystem::create_directories(noRepository);
    std::ofstream(noRepository / "Main.scene") << kTrackedText;
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_FALSE(git.Initialize(noRepository, m_StatusPolls, m_Git)) << "no .git in the folder or above it";
    std::optional<std::string> original = std::string{};
    EXPECT_TRUE(WarningsOf([&]() { original = git.ReadHeadContent(noRepository / "Main.scene"); }).empty());
    EXPECT_FALSE(original.has_value());
}

TEST_F(GitHeadContentTests, AFailedReadWarnsOnceWithGitsFirstErrorLine)
{
    // HEAD holds the file, but its content is gone from the object store.
    const GitCommandExecutor::Result blob =
        GitCommandExecutor::Execute(m_Git, Project(), {"rev-parse", "HEAD:Main.scene"}, true);
    ASSERT_TRUE(blob.success);
    const std::string id = blob.output.substr(0, blob.output.find_first_of("\r\n"));
    const std::filesystem::path object = Project() / ".git" / "objects" / id.substr(0, 2) / id.substr(2);
    std::filesystem::permissions(object, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    ASSERT_TRUE(std::filesystem::remove(object));

    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    std::optional<std::string> original = std::string{};
    const std::vector<std::string> warnings = WarningsOf([&]() { original = git.ReadHeadContent(Tracked()); });
    EXPECT_FALSE(original.has_value());
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("Main.scene"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("Run git show \"HEAD:Main.scene\""), std::string::npos) << warnings[0];
    EXPECT_EQ(warnings[0].find('\n'), std::string::npos) << "one line of git's error: " << warnings[0];
}

TEST_F(GitHeadContentTests, ARepositoryThatGitCannotReadWarnsOnce)
{
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, m_Git));
    // A bad line in the repository's configuration: every git command in the folder exits with 128.
    std::ofstream(Project() / ".git" / "config", std::ios::binary | std::ios::app) << "[core\n";
    std::optional<std::string> original = std::string{};
    const std::vector<std::string> warnings = WarningsOf([&]() { original = git.ReadHeadContent(Tracked()); });
    EXPECT_FALSE(original.has_value());
    ASSERT_EQ(warnings.size(), 1u);
    // Only the Editor's own text: git's message depends on its language and its version.
    EXPECT_NE(warnings[0].find("cannot read Main.scene at HEAD"), std::string::npos) << warnings[0];
}

} // namespace GameEngine
