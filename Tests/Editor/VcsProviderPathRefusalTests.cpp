// The four version control providers against a stand-in tool: a copy of the DetachedStartProbe fixture under a
// made-up name writes its arguments into a mark file and exits. No svn, dv, lore or git runs. Each provider refuses a
// path that has no form inside its repository before it starts the tool, and builds the same arguments as before for
// a file inside it. An empty path still asks for the log of the whole repository.

#include "DiversionIntegration.h"
#include "GitIntegration.h"
#include "LogCapture.h"
#include "LoreIntegration.h"
#include "SVNIntegration.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"
#include "VCSIntegration/VCSStatusPollHost.h"

#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace GameEngine
{
namespace
{

namespace fs = std::filesystem;

#if defined(_WIN32)
constexpr const char* kExecutableSuffix = ".exe";
// A made-up program name that no installed tool has.
constexpr const char* kStandInFile = "ge-vcs-stand-in-7d21.exe";
#else
constexpr const char* kExecutableSuffix = "";
constexpr const char* kStandInFile = "ge-vcs-stand-in-7d21";
#endif
// DetachedStartProbe writes this file beside itself: the argument count, then one argument on each line.
constexpr const char* kMarkFile = "detached-start-mark.txt";
constexpr std::string_view kLiveProbe = "VcsProviderPathRefusalTests: the capture is live";

// One action of a provider on one path. It returns true when the action reports success or content.
struct PathAction
{
    std::string Name;
    std::function<bool(const fs::path&)> Run;
    // A read (content, lock state) refuses with no warning: its caller owns the message.
    bool Warns = true;
};

// One action on a file inside the repository and the arguments that the tool gets.
struct ArgumentPin
{
    std::string Name;
    std::function<void()> Run;
    std::vector<std::string> Arguments;
};

// A refused path and the words of the warning that tell its reason.
struct RefusedPath
{
    std::string Name;
    fs::path Path;
    std::string_view Reason;
};

class VcsProviderPathRefusalTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const fs::path self = Platform::GetExecutablePath();
        ASSERT_FALSE(self.empty());
        fs::create_directories(ToolFolder());
        fs::copy_file(self.parent_path() / (std::string("DetachedStartProbe") + kExecutableSuffix), StandIn());
        fs::create_directories(Project() / "Assets");
        std::ofstream(Project() / "Assets" / "a b.png", std::ios::binary) << "inside\n";
        std::ofstream(Project() / "..cache", std::ios::binary) << "inside\n";
        fs::create_directories(m_Temp.Path() / "Sibling");
        std::ofstream(m_Temp.Path() / "Sibling" / "x.png", std::ios::binary) << "outside\n";
    }

    void TearDown() override
    {
        SVNIntegration::GetInstance().Shutdown();
        DiversionIntegration::GetInstance().Shutdown();
        LoreIntegration::GetInstance().Shutdown();
        GitIntegration::GetInstance().Shutdown();
    }

    // The folder that marks the project as a working copy of a provider, such as ".svn".
    void MakeWorkingCopy(std::string_view metadataFolder) const { fs::create_directories(Project() / metadataFolder); }

    // The arguments of the last start of the stand-in since ClearMark, or nothing when it did not start.
    std::optional<std::vector<std::string>> TakeMark() const
    {
        std::ifstream mark(ToolFolder() / kMarkFile, std::ios::binary);
        if (!mark)
            return std::nullopt;
        std::vector<std::string> arguments;
        std::string line;
        std::getline(mark, line);
        while (std::getline(mark, line))
            arguments.push_back(line);
        mark.close();
        ClearMark();
        return arguments;
    }

    void ClearMark() const
    {
        std::error_code error;
        fs::remove(ToolFolder() / kMarkFile, error);
    }

    // The warnings that `run` logs. Fails the test when the capture does not see a line of its own.
    std::vector<std::string> WarningsOf(const std::function<void()>& run) const
    {
        std::vector<std::string> warnings;
        {
            const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
            Logger::Log::Warning("{}", kLiveProbe);
            run();
        }
        const auto probe = std::find(warnings.begin(), warnings.end(), kLiveProbe);
        EXPECT_NE(probe, warnings.end()) << "the capture saw nothing";
        if (probe != warnings.end())
            warnings.erase(probe);
        return warnings;
    }

    // Each path that has no form inside the repository. The relative name resolves against the current folder of
    // the test, which is outside the repository; its result is the empty form that a path on another drive gets.
    std::vector<RefusedPath> RefusedPaths() const
    {
        return {
            {"a file in a sibling folder", m_Temp.Path() / "Sibling" / "x.png", "outside the repository"},
            {"a relative name", "NotInTheRepository.png", "outside the repository"},
            {"the root", Project(), "the root of the repository"},
            {"the root with a separator at its end", Project() / "", "the root of the repository"},
            {"an empty path", fs::path(), "the path is empty"},
        };
    }

    // Runs each action on each refused path: the action fails, the tool does not start, and an action logs one
    // warning that tells the reason.
    void ExpectEachRefusedPathStartsNothing(const std::vector<PathAction>& actions) const
    {
        for (const PathAction& action : actions)
        {
            for (const RefusedPath& refused : RefusedPaths())
            {
                SCOPED_TRACE(action.Name + " of " + refused.Name);
                ClearMark();
                bool succeeded = true;
                const std::vector<std::string> warnings = WarningsOf([&]() { succeeded = action.Run(refused.Path); });
                EXPECT_FALSE(succeeded);
                const std::optional<std::vector<std::string>> started = TakeMark();
                EXPECT_FALSE(started.has_value()) << "the tool started with " << Joined(*started);
                if (!action.Warns)
                {
                    EXPECT_TRUE(warnings.empty()) << Joined(warnings);
                    continue;
                }
                EXPECT_EQ(warnings.size(), 1u) << Joined(warnings);
                if (warnings.size() != 1)
                    continue;
                EXPECT_NE(warnings[0].find(refused.Reason), std::string::npos) << warnings[0];
            }
        }
    }

    void ExpectArguments(const std::vector<ArgumentPin>& pins) const
    {
        for (const ArgumentPin& pin : pins)
        {
            ClearMark();
            pin.Run();
            const std::optional<std::vector<std::string>> started = TakeMark();
            ASSERT_TRUE(started.has_value()) << pin.Name << ": the tool did not start";
            EXPECT_EQ(*started, pin.Arguments) << pin.Name;
        }
    }

    static std::string Joined(const std::vector<std::string>& parts)
    {
        std::string text;
        for (const std::string& part : parts)
            text += "[" + part + "]";
        return text;
    }

    fs::path Project() const { return m_Temp.Path() / "Project"; }
    fs::path ToolFolder() const { return m_Temp.Path() / "Tool"; }
    fs::path StandIn() const { return ToolFolder() / kStandInFile; }
    fs::path Inside() const { return Project() / "Assets" / "a b.png"; }
    fs::path InsideTarget() const { return Project() / "Assets" / "c.png"; }
    fs::path Outside() const { return m_Temp.Path() / "Sibling" / "x.png"; }
    // The repository form of Inside() with native separators and with '/'.
    static std::string NativeInside() { return PathToNativeUtf8(fs::path("Assets") / "a b.png"); }
    static std::string NativeTarget() { return PathToNativeUtf8(fs::path("Assets") / "c.png"); }
    static constexpr std::string_view kGenericInside = "Assets/a b.png";
    static constexpr std::string_view kGenericTarget = "Assets/c.png";

    TestUtils::ScopedTempDir m_Temp{TestUtils::MakeUniqueTempDirectory("ge_vcs_refusal")};
    // No workers: each status poll runs on the test thread, inside Initialize.
    JobSystem::WorkStealingThreadPool m_Pool{0};
    // After the pool, so it is destroyed first; TearDown stops each poller before either.
    VCSStatusPollHost m_StatusPolls{m_Pool};
};

// A Move with one path inside and the other refused.
std::vector<PathAction> MoveBothWays(const std::function<bool(const fs::path&, const fs::path&)>& move,
                                     const fs::path& inside)
{
    return {
        {"Move from the path", [=](const fs::path& path) { return move(path, inside); }},
        {"Move to the path", [=](const fs::path& path) { return move(inside, path); }},
    };
}

} // namespace

TEST_F(VcsProviderPathRefusalTests, SvnStartsNoToolForAPathOutsideItsWorkingCopy)
{
    MakeWorkingCopy(".svn");
    SVNIntegration& svn = SVNIntegration::GetInstance();
    ASSERT_TRUE(svn.Initialize(Project(), m_StatusPolls, StandIn()));
    std::vector<PathAction> actions = {
        {"Add", [&](const fs::path& path) { return svn.Add(path); }},
        {"Remove", [&](const fs::path& path) { return svn.Remove(path); }},
        {"Revert", [&](const fs::path& path) { return svn.Revert(path); }},
        {"IsIgnored", [&](const fs::path& path) { return svn.IsIgnored(path); }},
        {"Lock", [&](const fs::path& path) { return svn.Lock(path); }},
        {"Unlock", [&](const fs::path& path) { return svn.Unlock(path); }},
        {"OpenDiff", [&](const fs::path& path) { return svn.OpenDiff(path); }},
        {"ReadBaseContent", [&](const fs::path& path) { return svn.ReadBaseContent(path).has_value(); }, false},
    };
    for (PathAction& move : MoveBothWays([&](const fs::path& from, const fs::path& to) { return svn.Move(from, to); },
                                         Inside()))
        actions.push_back(std::move(move));
    ExpectEachRefusedPathStartsNothing(actions);
}

TEST_F(VcsProviderPathRefusalTests, SvnShowsNoLogForAPathOutsideItsWorkingCopy)
{
    MakeWorkingCopy(".svn");
    SVNIntegration& svn = SVNIntegration::GetInstance();
    ASSERT_TRUE(svn.Initialize(Project(), m_StatusPolls, StandIn()));
    ClearMark();
    const std::vector<std::string> warnings = WarningsOf([&]() { EXPECT_TRUE(svn.GetLog(Outside(), 7).empty()); });
    const std::optional<std::vector<std::string>> started = TakeMark();
    EXPECT_FALSE(started.has_value()) << "the tool started for a refused path with " << Joined(*started);
    EXPECT_EQ(warnings.size(), 1u) << Joined(warnings);
}

TEST_F(VcsProviderPathRefusalTests, SvnGivesTheToolTheSameArgumentsForAFileInside)
{
    MakeWorkingCopy(".svn");
    SVNIntegration& svn = SVNIntegration::GetInstance();
    ASSERT_TRUE(svn.Initialize(Project(), m_StatusPolls, StandIn()));
    const std::string native = NativeInside();
    ExpectArguments({
        {"Add", [&]() { svn.Add(Inside()); }, {"add", "--", native}},
        {"Remove", [&]() { svn.Remove(Inside()); }, {"remove", "--", native}},
        {"Move", [&]() { svn.Move(Inside(), InsideTarget()); }, {"move", "--", native, NativeTarget()}},
        {"Revert", [&]() { svn.Revert(Inside()); }, {"revert", "--", native}},
        {"IsIgnored", [&]() { svn.IsIgnored(Inside()); }, {"status", "--no-ignore", "--", native}},
        {"Lock", [&]() { svn.Lock(Inside()); }, {"lock", "--", native}},
        {"Unlock", [&]() { svn.Unlock(Inside()); }, {"unlock", "--", native}},
        {"GetLog", [&]() { svn.GetLog(Inside(), 7); }, {"log", "--limit", "7", "--xml", "--", native}},
        {"OpenDiff", [&]() { svn.OpenDiff(Inside()); }, {"diff", "--", native}},
        {"ReadBaseContent", [&]() { svn.ReadBaseContent(Inside()); },
         {"cat", "-r", "BASE", "--", std::string(kGenericInside)}},
        {"Revert of ..cache", [&]() { svn.Revert(Project() / "..cache"); }, {"revert", "--", "..cache"}},
    });
}

TEST_F(VcsProviderPathRefusalTests, SvnReadsTheLogOfTheWholeWorkingCopyForAnEmptyPath)
{
    MakeWorkingCopy(".svn");
    SVNIntegration& svn = SVNIntegration::GetInstance();
    ASSERT_TRUE(svn.Initialize(Project(), m_StatusPolls, StandIn()));
    ExpectArguments({{"GetLog of an empty path", [&]() { svn.GetLog({}, 7); }, {"log", "--limit", "7", "--xml"}}});
}

TEST_F(VcsProviderPathRefusalTests, DiversionStartsNoToolForAPathOutsideItsWorkspace)
{
    MakeWorkingCopy(".diversion");
    DiversionIntegration& diversion = DiversionIntegration::GetInstance();
    ASSERT_TRUE(diversion.Initialize(Project(), m_StatusPolls, StandIn()));
    std::vector<PathAction> actions = {
        {"Add", [&](const fs::path& path) { return diversion.Add(path); }},
        {"Remove", [&](const fs::path& path) { return diversion.Remove(path); }},
        {"Revert", [&](const fs::path& path) { return diversion.Revert(path); }},
        {"OpenDiff", [&](const fs::path& path) { return diversion.OpenDiff(path); }},
        {"ReadBaseContent", [&](const fs::path& path) { return diversion.ReadBaseContent(path).has_value(); }, false},
    };
    for (PathAction& move : MoveBothWays(
             [&](const fs::path& from, const fs::path& to) { return diversion.Move(from, to); }, Inside()))
        actions.push_back(std::move(move));
    ExpectEachRefusedPathStartsNothing(actions);
}

TEST_F(VcsProviderPathRefusalTests, DiversionShowsNoLogForAPathOutsideItsWorkspace)
{
    MakeWorkingCopy(".diversion");
    DiversionIntegration& diversion = DiversionIntegration::GetInstance();
    ASSERT_TRUE(diversion.Initialize(Project(), m_StatusPolls, StandIn()));
    ClearMark();
    const std::vector<std::string> warnings =
        WarningsOf([&]() { EXPECT_TRUE(diversion.GetLog(Outside(), 7).empty()); });
    const std::optional<std::vector<std::string>> started = TakeMark();
    EXPECT_FALSE(started.has_value()) << "the tool started for a refused path with " << Joined(*started);
    EXPECT_EQ(warnings.size(), 1u) << Joined(warnings);
}

TEST_F(VcsProviderPathRefusalTests, DiversionGivesTheToolTheSameArgumentsForAFileInside)
{
    MakeWorkingCopy(".diversion");
    DiversionIntegration& diversion = DiversionIntegration::GetInstance();
    ASSERT_TRUE(diversion.Initialize(Project(), m_StatusPolls, StandIn()));
    const std::string native = NativeInside();
    const std::string generic(kGenericInside);
    ExpectArguments({
        {"Add", [&]() { diversion.Add(Inside()); }, {"add", native}},
        {"Remove", [&]() { diversion.Remove(Inside()); }, {"rm", native}},
        {"Move", [&]() { diversion.Move(Inside(), InsideTarget()); }, {"mv", native, NativeTarget()}},
        {"Revert", [&]() { diversion.Revert(Inside()); }, {"reset", generic}},
        {"GetLog", [&]() { diversion.GetLog(Inside(), 7); }, {"log", "--limit", "7", native}},
        {"OpenDiff", [&]() { diversion.OpenDiff(Inside()); }, {"diff", generic}},
        {"ReadBaseContent", [&]() { diversion.ReadBaseContent(Inside()); }, {"cat", generic}},
        {"Revert of ..cache", [&]() { diversion.Revert(Project() / "..cache"); }, {"reset", "..cache"}},
    });
}

TEST_F(VcsProviderPathRefusalTests, DiversionReadsTheLogOfTheWholeWorkspaceForAnEmptyPath)
{
    MakeWorkingCopy(".diversion");
    DiversionIntegration& diversion = DiversionIntegration::GetInstance();
    ASSERT_TRUE(diversion.Initialize(Project(), m_StatusPolls, StandIn()));
    ExpectArguments({{"GetLog of an empty path", [&]() { diversion.GetLog({}, 7); }, {"log", "--limit", "7"}}});
}

TEST_F(VcsProviderPathRefusalTests, LoreStartsNoToolForAPathOutsideItsWorkspace)
{
    MakeWorkingCopy(".lore");
    LoreIntegration& lore = LoreIntegration::GetInstance();
    ASSERT_TRUE(lore.Initialize(Project(), m_StatusPolls, StandIn()));
    std::vector<PathAction> actions = {
        {"Add", [&](const fs::path& path) { return lore.Add(path); }},
        {"Remove", [&](const fs::path& path) { return lore.Remove(path); }},
        {"Revert", [&](const fs::path& path) { return lore.Revert(path); }},
        {"OpenDiff", [&](const fs::path& path) { return lore.OpenDiff(path); }},
        {"ReadCommittedContent", [&](const fs::path& path) { return !lore.ReadCommittedContent(path).empty(); },
         false},
    };
    for (PathAction& move :
         MoveBothWays([&](const fs::path& from, const fs::path& to) { return lore.Move(from, to); }, Inside()))
        actions.push_back(std::move(move));
    ExpectEachRefusedPathStartsNothing(actions);
}

TEST_F(VcsProviderPathRefusalTests, LoreShowsNoLogForAPathOutsideItsWorkspace)
{
    MakeWorkingCopy(".lore");
    LoreIntegration& lore = LoreIntegration::GetInstance();
    ASSERT_TRUE(lore.Initialize(Project(), m_StatusPolls, StandIn()));
    ClearMark();
    const std::vector<std::string> warnings = WarningsOf([&]() { EXPECT_TRUE(lore.GetLog(Outside(), 7).empty()); });
    EXPECT_FALSE(TakeMark().has_value()) << "the history of the whole repository was read";
    EXPECT_EQ(warnings.size(), 1u) << Joined(warnings);
}

TEST_F(VcsProviderPathRefusalTests, LoreGivesTheToolTheSameArgumentsForAFileInside)
{
    MakeWorkingCopy(".lore");
    LoreIntegration& lore = LoreIntegration::GetInstance();
    ASSERT_TRUE(lore.Initialize(Project(), m_StatusPolls, StandIn()));
    const std::string generic(kGenericInside);
    const std::string target(kGenericTarget);
    ExpectArguments({
        {"Add", [&]() { lore.Add(Inside()); }, {"--no-pager", "--non-interactive", "stage", generic}},
        {"Remove", [&]() { lore.Remove(Inside()); }, {"--no-pager", "--non-interactive", "stage", generic}},
        {"Move", [&]() { lore.Move(Inside(), InsideTarget()); },
         {"--no-pager", "--non-interactive", "stage", "move", generic, target}},
        {"Revert", [&]() { lore.Revert(Inside()); }, {"--no-pager", "--non-interactive", "reset", generic}},
        {"GetLog", [&]() { lore.GetLog(Inside(), 7); },
         {"--no-pager", "--non-interactive", "--json", "file", "history", generic, "7"}},
        {"OpenDiff", [&]() { lore.OpenDiff(Inside()); }, {"--no-pager", "--non-interactive", "diff", generic}},
    });
}

TEST_F(VcsProviderPathRefusalTests, LoreReadsTheHistoryOfTheWholeRepositoryForAnEmptyPath)
{
    MakeWorkingCopy(".lore");
    LoreIntegration& lore = LoreIntegration::GetInstance();
    ASSERT_TRUE(lore.Initialize(Project(), m_StatusPolls, StandIn()));
    ExpectArguments({{"GetLog of an empty path", [&]() { lore.GetLog({}, 7); },
                      {"--no-pager", "--non-interactive", "--json", "history", "7"}}});
}

TEST_F(VcsProviderPathRefusalTests, LoreAcceptsAFileWhoseNameBeginsWithTwoDots)
{
    MakeWorkingCopy(".lore");
    LoreIntegration& lore = LoreIntegration::GetInstance();
    ASSERT_TRUE(lore.Initialize(Project(), m_StatusPolls, StandIn()));
    // The status poll of the stand-in lists no change, so a file inside reads Clean.
    EXPECT_EQ(lore.GetFileStatus(Project() / "..cache"), VCSFileStatus::Clean);
    ExpectArguments({
        {"Revert of ..cache", [&]() { lore.Revert(Project() / "..cache"); },
         {"--no-pager", "--non-interactive", "reset", "..cache"}},
        {"GetLog of ..cache", [&]() { lore.GetLog(Project() / "..cache", 7); },
         {"--no-pager", "--non-interactive", "--json", "file", "history", "..cache", "7"}},
    });
}

TEST_F(VcsProviderPathRefusalTests, GitStartsNoToolForAPathOutsideItsRepository)
{
    MakeWorkingCopy(".git");
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, StandIn()));
    std::vector<PathAction> actions = {
        {"Add", [&](const fs::path& path) { return git.Add(path); }},
        {"Remove", [&](const fs::path& path) { return git.Remove(path); }},
        {"Revert", [&](const fs::path& path) { return git.Revert(path); }},
        {"IsIgnored", [&](const fs::path& path) { return git.IsIgnored(path); }},
        {"LockFile", [&](const fs::path& path) { return git.LockFile(path); }},
        {"UnlockFile", [&](const fs::path& path) { return git.UnlockFile(path); }},
        {"OpenDiff", [&](const fs::path& path) { return git.OpenDiff(path); }},
        {"ReadHeadContent", [&](const fs::path& path) { return git.ReadHeadContent(path).has_value(); }, false},
        {"IsLocked", [&](const fs::path& path) { return git.IsLocked(path); }, false},
        {"GetLockInfo",
         [&](const fs::path& path) { return git.GetLockInfo(path).State != VCSLockState::Unsupported; }, false},
    };
    for (PathAction& move :
         MoveBothWays([&](const fs::path& from, const fs::path& to) { return git.Move(from, to); }, Inside()))
        actions.push_back(std::move(move));
    ExpectEachRefusedPathStartsNothing(actions);
}

TEST_F(VcsProviderPathRefusalTests, GitGivesTheToolTheSameArgumentsForAFileInside)
{
    MakeWorkingCopy(".git");
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, StandIn()));
    const std::string native = NativeInside();
    ExpectArguments({
        {"Add", [&]() { git.Add(Inside()); }, {"add", "--", ":(literal)" + native}},
        {"Revert", [&]() { git.Revert(Inside()); }, {"checkout", "--", ":(literal)" + native}},
        {"GetLog", [&]() { git.GetLog(Inside(), 7); },
         {"log", "--max-count=7", "--pretty=format:%H%x1f%an%x1f%ad%x1f%s", "--date=iso", "--",
          ":(icase,literal)" + std::string(kGenericInside)}},
        {"IsLocked", [&]() { git.IsLocked(Inside()); }, {"lfs", "locks", "--json"}},
        {"Revert of ..cache", [&]() { git.Revert(Project() / "..cache"); }, {"checkout", "--", ":(literal)..cache"}},
    });
}

TEST_F(VcsProviderPathRefusalTests, GitReadsTheLogOfTheWholeRepositoryForAnEmptyPath)
{
    MakeWorkingCopy(".git");
    GitIntegration& git = GitIntegration::GetInstance();
    ASSERT_TRUE(git.Initialize(Project(), m_StatusPolls, StandIn()));
    ExpectArguments({{"GetLog of an empty path", [&]() { git.GetLog({}, 7); },
                      {"log", "--max-count=7", "--pretty=format:%H%x1f%an%x1f%ad%x1f%s", "--date=iso"}}});
}

} // namespace GameEngine
