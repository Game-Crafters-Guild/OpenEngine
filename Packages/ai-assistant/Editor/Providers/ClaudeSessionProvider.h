#pragma once

#include "CliSessionProvider.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace GameEngine
{
/// The user's own Claude Code login, run as `claude -p` with stream-json output and no permission
/// prompts. A turn holds at most the editor's own tools, and Read in the working folders when it
/// names a project image (TurnArguments).
class ClaudeSessionProvider final : public CliSessionProvider
{
public:
    /// The provider's id (Id()).
    static constexpr std::string_view kId = "claude-session";
    /// The executable the settings default to: the native installer's `claude` on PATH.
    static constexpr std::string_view kDefaultExecutable = "claude";
    /// The oldest Claude Code that has every flag a turn passes (`--permission-prompts`).
    static constexpr uint32_t kMinimumVersion[3] = {2, 1, 259};

    /// The levels `--effort` accepts (claude 2.1.296), lowest first. Claude Code warns
    /// about any other value and ignores it.
    static constexpr std::string_view kEffortLevels[] = {"low", "medium", "high", "xhigh", "max"};

    using CliSessionProvider::CliSessionProvider;

    std::string_view Id() const override { return kId; }
    /// A local session's capabilities; it sends images (TurnInput) and opens those of the project itself.
    ProviderCapabilities Capabilities() const override;

    /// The sessions under `<CLAUDE_CONFIG_DIR or ~/.claude>/projects/` for the
    /// working directory (CliSessionFiles::ReadClaudeSessions).
    CliSessionList ListSessions(const CancelToken& cancel) const override;

    /// The fixed flags, then the flags the request needs (images, resume, Read and its bound, tools,
    /// model, effort, system prompt). Each turn is a process of its own and takes its own flags.
    std::vector<std::string> TurnArguments(const AgentTurnRequest& request) const override;
    /// The prompt's text; with images, one stream-json user message that holds the tag of each image,
    /// the image block of each image that goes as bytes, then the text (ClaudeUserContent).
    std::string TurnInput(const AgentTurnRequest& request) const override;
    /// The first image of the project whose file does not hold what was added
    /// (PromptFiles::ProjectImageRefusal), else a stdin message over the Claude API's request limit.
    std::string TurnRefusal(const AgentTurnRequest& request, std::string_view input) const override;

private:
    std::string_view DisplayName() const override { return "Claude Code"; }
    std::string_view ProgramName() const override { return "claude"; }
    /// The native installer's `~/.local/bin`, the older `~/.claude/local`, the package-manager
    /// folders, and npm's folder on Windows (its command script, listed refused).
    std::vector<std::filesystem::path> InstallFolders(const SearchRoots& roots) const override;
    /// A version line at or above kMinimumVersion fits.
    std::string VersionRefusal(const CommandOutput& output) const override;
    /// "Claude Code 2.1.290", as the page names a version everywhere.
    std::string CandidateVersion(const CommandOutput& output) const override;
    /// The Claude desktop app, by the folders it installs to.
    std::string OtherAppAt(std::string_view path) const override;
    /// The turn names an image of the project by its path, so the session opens it with Read.
    bool OpensImages(const AgentTurnRequest& request) const;
    void ReadLine(std::string_view line, TurnState& turn) const override;
    /// A `stream_event` record: its text delta, if it carries one.
    static void ReadTextDelta(const nlohmann::json& record, TurnState& turn);
    /// An `assistant` record: its tool calls.
    static void ReadToolCalls(const nlohmann::json& record, TurnState& turn);
    /// A `user` record: the results of the tool calls, of which the failed ones are reported.
    static void ReadToolResults(const nlohmann::json& record, TurnState& turn);
    static std::string FirstErrorLine(const nlohmann::json& toolResult);
    /// The `result` record: the outcome and the accounting.
    static void ReadResult(const nlohmann::json& record, TurnState& turn);
    /// `claude --version` printed a version at or above kMinimumVersion.
    SetupStep CheckProgram(const CancelToken& cancel, SetupSurface surface) const override;
    /// `claude auth status`: the reported authMethod, never the account's email or
    /// organization.
    SetupStep CheckLogin(const CancelToken& cancel, SetupSurface surface) const override;
    std::string ProgramToPick() const override;
    std::string InstallSource() const override;
    std::string InstallProgramText() const override;
    /// The desktop app, for a silent program or one under the app's install folders.
    std::string DesktopAppHint(bool printedNothing) const override;
};
} // namespace GameEngine
