// Find it (CliSessionProvider::FindCandidates) over search roots that each test builds in a
// temp folder of its own, with copies of FakeAgentCli as the programs found: no test reads the
// real PATH or the user's folders, and none starts a program it did not put there.

#include "Providers/CancelToken.h"
#include "Providers/ClaudeSessionProvider.h"
#include "Providers/CodexSessionProvider.h"
#include "Providers/SetupStatus.h"
#include "ScopedEnvironmentVariable.h"

#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace GameEngine
{
namespace
{
using namespace std::chrono_literals;

#if defined(_WIN32)
constexpr const char* kExecutableSuffix = ".exe";
#else
constexpr const char* kExecutableSuffix = "";
#endif

std::filesystem::path FakeCli()
{
    return Platform::GetExecutablePath().parent_path() / (std::string("FakeAgentCli") + kExecutableSuffix);
}

// The path as a candidate names it: UTF-8, with this platform's separators.
std::string Shown(const std::filesystem::path& path)
{
    std::string text = PathToUtf8(path);
#if defined(_WIN32)
    std::replace(text.begin(), text.end(), '/', '\\');
#endif
    return text;
}

// A home folder and PATH folders under the temp folder, removed at the end. Its programs are
// copies of FakeAgentCli, each with the mode it runs in written beside it.
class FakeSearch
{
public:
    explicit FakeSearch(const char* name) : m_Root(std::filesystem::temp_directory_path() / name)
    {
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root / "home");
        Roots.Home = m_Root / "home";
    }
    ~FakeSearch()
    {
        std::error_code error;
        std::filesystem::remove_all(m_Root, error);
    }

    // Copies FakeAgentCli to `folder` (under the root) as `program`; `mode` is its FAKE_AGENT_CLI_MODE.
    std::filesystem::path Install(const std::filesystem::path& folder, const char* program, const char* mode = "")
    {
        const std::filesystem::path target = m_Root / folder / (std::string(program) + kExecutableSuffix);
        std::filesystem::create_directories(target.parent_path());
        std::filesystem::copy_file(FakeCli(), target, std::filesystem::copy_options::overwrite_existing);
        if (*mode != '\0')
            std::ofstream(target.parent_path() / "fake-agent-cli.mode", std::ios::binary) << mode;
        return target;
    }

    // Writes `text` to `folder`/`file` under the root: a file the search finds and cannot start.
    std::filesystem::path Write(const std::filesystem::path& folder, const std::string& file, const char* text)
    {
        const std::filesystem::path target = m_Root / folder / file;
        std::filesystem::create_directories(target.parent_path());
        std::ofstream(target, std::ios::binary) << text;
#if !defined(_WIN32)
        std::filesystem::permissions(target, std::filesystem::perms::owner_all);
#endif
        return target;
    }

    std::filesystem::path Folder(const std::filesystem::path& relative) const { return m_Root / relative; }

    CliSessionProvider::SearchRoots Roots;

private:
    std::filesystem::path m_Root;
};
} // namespace

TEST(ProgramCandidatesTests, AProgramThatPathAndAnInstallFolderBothReachIsListedOnce)
{
    FakeSearch search("ge-find-it-once");
    const std::filesystem::path program = search.Install("home/.local/bin", "claude");
    search.Roots.PathFolders = {search.Folder("home/.local/bin")};
    const ClaudeSessionProvider provider("claude", {});

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0].Path, Shown(program));
    EXPECT_TRUE(candidates[0].Usable) << candidates[0].Reason;
    EXPECT_EQ(candidates[0].Version, "Claude Code 2.1.290");
    EXPECT_EQ(candidates[0].Reason, "");
}

TEST(ProgramCandidatesTests, TheCandidatesThatFitComeFirstAndAnOldOneNamesTheUpdate)
{
    FakeSearch search("ge-find-it-order");
    const std::filesystem::path old = search.Install("tools", "claude", "version 2.1.100");
    const std::filesystem::path current = search.Install("home/.local/bin", "claude");
    search.Roots.PathFolders = {search.Folder("tools")};
    const ClaudeSessionProvider provider("claude", {});

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    ASSERT_EQ(candidates.size(), 2u);
    EXPECT_EQ(candidates[0].Path, Shown(current));
    EXPECT_TRUE(candidates[0].Usable);
    EXPECT_EQ(candidates[1].Path, Shown(old));
    EXPECT_FALSE(candidates[1].Usable);
    EXPECT_EQ(candidates[1].Version, "Claude Code 2.1.100");
    EXPECT_EQ(candidates[1].Reason,
              "Older than 2.1.259. Run \"claude update\" in a terminal, then click Find it again.");
}

TEST(ProgramCandidatesTests, AFileThatExistsAndDoesNotStartIsRefused)
{
    FakeSearch search("ge-find-it-no-start");
    const std::filesystem::path file = search.Write("tools", std::string("claude") + kExecutableSuffix, "not a program");
    search.Roots.PathFolders = {search.Folder("tools")};
    const ClaudeSessionProvider provider("claude", {});

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0].Path, Shown(file));
    EXPECT_FALSE(candidates[0].Usable);
    EXPECT_EQ(candidates[0].Version, "");
    EXPECT_FALSE(candidates[0].Reason.empty());
#if defined(_WIN32)
    EXPECT_EQ(candidates[0].Reason, "Could not start this program. Use Claude Code's claude.exe instead.");
#endif
}

// An empty file, as a download that failed can leave, is a file that does not start on every platform.
TEST(ProgramCandidatesTests, AnEmptyFileIsRefusedAsAProgramThatCouldNotStart)
{
    FakeSearch search("ge-find-it-empty");
    const std::filesystem::path file = search.Write("tools", std::string("claude") + kExecutableSuffix, "");
    search.Roots.PathFolders = {search.Folder("tools")};
    const ClaudeSessionProvider provider("claude", {});

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0].Path, Shown(file));
    EXPECT_FALSE(candidates[0].Usable);
    EXPECT_EQ(candidates[0].Version, "");
#if defined(_WIN32)
    EXPECT_EQ(candidates[0].Reason, "Could not start this program. Use Claude Code's claude.exe instead.");
#else
    EXPECT_EQ(candidates[0].Reason, "Could not start this program. Use Claude Code's claude program instead.");
#endif
}

TEST(ProgramCandidatesTests, AProgramThatPrintsWithoutEndIsStoppedAtTheSizeBound)
{
    FakeSearch search("ge-find-it-endless");
    search.Install("tools", "claude", "endless-version");
    search.Roots.PathFolders = {search.Folder("tools")};
    const ClaudeSessionProvider provider("claude", {});

    const auto start = std::chrono::steady_clock::now();
    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    EXPECT_LT(std::chrono::steady_clock::now() - start, 10s) << "the size bound ends it, not the 20 s time limit";
    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_FALSE(candidates[0].Usable);
    EXPECT_TRUE(candidates[0].Reason.starts_with("Printed more than 64 KB for \"claude --version\": this is not "
                                                 "Claude Code. Use "))
        << candidates[0].Reason;
}

// A line that never ends never reaches the line count: the dropped line still fails the check.
TEST(ProgramCandidatesTests, AProgramThatPrintsOneLineWithoutEndIsRefusedForItsSize)
{
    FakeSearch search("ge-find-it-endless-line");
    search.Install("tools", "claude", "endless-line");
    search.Roots.PathFolders = {search.Folder("tools")};
    const ClaudeSessionProvider provider("claude", {});

    const auto start = std::chrono::steady_clock::now();
    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    EXPECT_LT(std::chrono::steady_clock::now() - start, 40s);
    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_FALSE(candidates[0].Usable);
    EXPECT_TRUE(candidates[0].Reason.starts_with("Printed more than 64 KB for \"claude --version\"")) << candidates[0].Reason;
}

TEST(ProgramCandidatesTests, AProgramThatNeverAnswersIsStoppedAtTheTimeLimit)
{
    FakeSearch search("ge-find-it-silent-wait");
    search.Install("tools", "claude", "slow-version");
    search.Roots.PathFolders = {search.Folder("tools")};
    const ClaudeSessionProvider provider("claude", {});

    const auto start = std::chrono::steady_clock::now();
    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    EXPECT_LT(std::chrono::steady_clock::now() - start, 40s);
    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_FALSE(candidates[0].Usable);
    EXPECT_EQ(candidates[0].Reason, "Did not answer \"claude --version\" within 20 s. Run \"claude --version\" in a "
                                    "terminal to see what it waits for.");
}

TEST(ProgramCandidatesTests, AProgramUnderAFolderNameWithSpacesAndNonAsciiLettersIsFoundAndRuns)
{
    FakeSearch search("ge-find-it-names");
    // "Programme für 工具": a space, a Latin letter with an umlaut and two CJK characters.
    const std::filesystem::path folder = PathFromUtf8("Programme f\xC3\xBCr \xE5\xB7\xA5\xE5\x85\xB7");
    const std::filesystem::path program = search.Install(folder, "claude");
    search.Roots.PathFolders = {search.Folder(folder)};
    const ClaudeSessionProvider provider("claude", {});

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0].Path, Shown(program));
    EXPECT_TRUE(candidates[0].Usable) << candidates[0].Reason;
}

TEST(ProgramCandidatesTests, ASecondSearchFindsAProgramInstalledAfterTheFirst)
{
    FakeSearch search("ge-find-it-again");
    const ClaudeSessionProvider provider("claude", {});
    ASSERT_TRUE(provider.FindCandidates(search.Roots, CancelToken{}).empty());

    const std::filesystem::path program = search.Install("home/.local/bin", "claude");

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});
    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0].Path, Shown(program));
    EXPECT_EQ(provider.NoCandidateText(), "Claude Code was not found on PATH or in its install folders. Install "
                                          "Claude Code from claude.com/claude-code, then click Find it again.");
}

TEST(ProgramCandidatesTests, CodexIsFoundInAnEditorExtensionFolderByItsExactName)
{
    FakeSearch search("ge-find-it-codex");
    const std::filesystem::path bin = "home/.vscode/extensions/openai.chatgpt-1.2.3-win32-x64/bin/windows-x86_64";
    const std::filesystem::path codex = search.Install(bin, "codex");
    search.Install(bin, "codex-command-runner");
    const CodexSessionProvider provider("codex", {});

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0].Path, Shown(codex));
    EXPECT_TRUE(candidates[0].Usable) << candidates[0].Reason;
}

#if defined(_WIN32)
TEST(ProgramCandidatesTests, ACommandScriptAndAnAppAliasAreRefusedWithoutStartingThem)
{
    FakeSearch search("ge-find-it-kinds");
    // A script that would leave a file if it ran.
    const std::filesystem::path marker = search.Folder("ran.txt");
    const std::string script = "@echo ran> \"" + PathToUtf8(marker) + "\"\r\n";
    const std::filesystem::path cmd = search.Write("home/AppData/npm", "claude.cmd", script.c_str());
    const std::filesystem::path alias = search.Install("home/AppData/Microsoft/WindowsApps", "claude");
    search.Roots.AppData = search.Folder("home/AppData");
    search.Roots.PathFolders = {search.Folder("home/AppData/Microsoft/WindowsApps")};
    const ClaudeSessionProvider provider("claude", {});

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    ASSERT_EQ(candidates.size(), 2u);
    EXPECT_EQ(candidates[0].Path, Shown(alias));
    EXPECT_FALSE(candidates[0].Usable);
    EXPECT_EQ(candidates[0].Reason,
              "An app alias that opens an installed app, not Claude Code. Use Claude Code's claude.exe instead.");
    EXPECT_EQ(candidates[1].Path, Shown(cmd));
    EXPECT_FALSE(candidates[1].Usable);
    EXPECT_EQ(candidates[1].Reason,
              "A command script, which the editor does not run. Use claude.exe; install Claude Code from "
              "claude.com/claude-code.");
    EXPECT_FALSE(std::filesystem::exists(marker)) << "Find it started the script";
}
#endif

// A program in a folder the Claude desktop app installs to is that app: listed refused, never started.
TEST(ProgramCandidatesTests, TheClaudeDesktopAppIsRefusedWithoutStartingIt)
{
    FakeSearch search("ge-find-it-desktop-app");
    const std::filesystem::path marker = search.Folder("started.txt");
    const ScopedEnvironmentVariable startMarker("FAKE_AGENT_CLI_MARKER", PathToUtf8(marker).c_str());
    const std::filesystem::path app = search.Install("AnthropicClaude/app-1.0", "claude");
    search.Roots.PathFolders = {app.parent_path()};
    const ClaudeSessionProvider provider("claude", {});

    const std::vector<ProgramCandidate> candidates = provider.FindCandidates(search.Roots, CancelToken{});

    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_EQ(candidates[0].Path, Shown(app));
    EXPECT_FALSE(candidates[0].Usable);
    EXPECT_EQ(candidates[0].Version, "");
    EXPECT_TRUE(candidates[0].Reason.starts_with("The Claude desktop app is a different program")) << candidates[0].Reason;
    EXPECT_FALSE(std::filesystem::exists(marker)) << "Find it started the desktop app";
}

TEST(ProgramCandidatesTests, AVersionCheckOfAProgramThatPrintsWithoutEndFailsAtTheSizeBound)
{
    FakeSearch search("ge-find-it-endless-check");
    const std::filesystem::path program = search.Install("tools", "claude", "endless-version");
    const ClaudeSessionProvider provider(PathToUtf8(program), {});

    const auto start = std::chrono::steady_clock::now();
    const SetupStatus status = provider.CheckSetup(CancelToken{}, SetupSurface::SettingsPage, {});

    EXPECT_LT(std::chrono::steady_clock::now() - start, 10s) << "the size bound ends it, not the 20 s time limit";
    ASSERT_FALSE(status.Steps.empty());
    EXPECT_EQ(status.Steps[0].State, SetupStepState::Failed);
    EXPECT_EQ(status.Steps[0].Found, "The program at " + PathToUtf8(program) +
                                         " printed more than 64 KB for \"claude --version\".");
}
} // namespace GameEngine
