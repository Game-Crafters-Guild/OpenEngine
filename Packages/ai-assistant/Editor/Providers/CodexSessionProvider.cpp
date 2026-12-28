#include "CodexSessionProvider.h"

#include "CliSessionFiles.h"
#include "JsonFields.h"

#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <system_error>

#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace
{
// A request may wait on the editor (a capture, a confirmation) longer than Codex's
// 60 s default; the server's own time limit is 660 s.
constexpr int kToolTimeoutSeconds = 660;

// `text` as a TOML basic string, which is how `-c` reads a value.
std::string TomlString(std::string_view text)
{
    std::string quoted = "\"";
    for (const char c : text)
    {
        if (c == '"' || c == '\\')
            quoted += '\\';
        quoted += c;
    }
    return quoted + "\"";
}

// The `-c` entries that define the editor's MCP server for one turn: its command, its
// environment, the tools Codex may call, approval left to the editor's gate, and the
// time limit.
std::vector<std::string> ServerOverrides(const AgentToolAttachment& tools)
{
    const std::string key = "mcp_servers." + tools.ServerName + ".";
    std::string environment;
    for (const auto& [name, value] : tools.Environment)
        environment += (environment.empty() ? "" : ", ") + name + " = " + TomlString(value);
    std::string enabled;
    for (const std::string& tool : tools.ToolNames)
        enabled += (enabled.empty() ? "" : ", ") + TomlString(tool);
    const std::string entries[] = {
        key + "command=" + TomlString(tools.Node),
        key + "args=[" + TomlString(tools.ServerScript) + "]",
        key + "env={" + environment + "}",
        key + "enabled_tools=[" + enabled + "]",
        key + "default_tools_approval_mode=\"approve\"",
        key + "tool_timeout_sec=" + std::to_string(kToolTimeoutSeconds),
    };
    std::vector<std::string> arguments;
    for (const std::string& entry : entries)
    {
        arguments.push_back("-c");
        arguments.push_back(entry);
    }
    return arguments;
}

// The folders under the home folder where code editors keep their extensions.
constexpr const char* kExtensionFolders[] = {".vscode/extensions", ".vscode-insiders/extensions", ".cursor/extensions",
                                             ".windsurf/extensions"};
// The name every version of the Codex editor extension's folder starts with.
constexpr std::string_view kExtensionPrefix = "openai.chatgpt-";

// The subfolders of `folder`, by name, greatest first; none when it cannot be read.
std::vector<std::filesystem::path> SubfoldersNewestFirst(const std::filesystem::path& folder)
{
    std::vector<std::filesystem::path> subfolders;
    std::error_code error;
    for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
        if (it->is_directory(error))
            subfolders.push_back(it->path());
    std::sort(subfolders.begin(), subfolders.end(), std::greater<>());
    return subfolders;
}

} // namespace

std::vector<std::string> CodexSessionProvider::TurnArguments(const AgentTurnRequest& request) const
{
    // The exec options go before `resume`: the subcommand takes none of its own here.
    std::vector<std::string> arguments = {"exec", "--json", "--skip-git-repo-check"};
    if (!WorkingDirectory().empty())
    {
        arguments.push_back("-C");
        arguments.push_back(WorkingDirectory().string());
    }
    arguments.insert(arguments.end(), {"-s", "read-only"});
    if (request.Tools)
    {
        // The user's own configuration (and the MCP servers in it) stays out of the turn;
        // the login is still read from CODEX_HOME.
        arguments.push_back("--ignore-user-config");
        const std::vector<std::string> overrides = ServerOverrides(*request.Tools);
        arguments.insert(arguments.end(), overrides.begin(), overrides.end());
    }
    if (!request.Model.empty())
    {
        arguments.push_back("-m");
        arguments.push_back(request.Model);
    }
    if (!request.SessionId.empty())
    {
        arguments.push_back("resume");
        arguments.push_back(request.SessionId);
    }
    arguments.push_back("-");
    return arguments;
}

std::string CodexSessionProvider::ToolsBlocker(const std::string& node, uint16_t port,
                                               const CancelToken& cancel) const
{
    const std::string probe = "require('net').connect(" + std::to_string(port) +
                              ",'127.0.0.1').on('connect',function(){console.log('CONNECTED');process.exit(0)})"
                              ".on('error',function(e){console.log('REFUSED '+e.code);process.exit(0)})";
    const CommandOutput output =
        RunCommand({"sandbox", "-c", "sandbox_mode=\"read-only\"", "--", node, "-e", probe}, cancel);
    if (output.Failure.empty() && output.Stdout.find("REFUSED") != std::string::npos)
        return {};
    if (output.Failure.empty() && output.Stdout.find("CONNECTED") != std::string::npos)
        return "Codex's shell can reach the editor's port outside the assistant's checks, so Codex runs as a "
               "conversation only. Use Claude (Subscription) for the editor's tools.";
    std::string reason = output.Failure.empty() ? "exit code " + std::to_string(output.ExitCode) : output.Failure;
    if (const std::string stderrLine = QuotedLastLine(output.Stderr); !stderrLine.empty())
        reason += ": " + stderrLine;
    return "Codex's sandbox could not be checked (" + reason +
           "), so Codex runs as a conversation only. Check Settings > AI Assistant > Codex executable, and that "
           "CODEX_HOME, when set, names an existing folder.";
}

void CodexSessionProvider::ReadLine(std::string_view line, TurnState& turn) const
{
    const nlohmann::json record = nlohmann::json::parse(line, nullptr, false);
    if (!record.is_object())
        return;

    TurnResult& result = turn.Result;
    const std::string type = JsonFields::String(record, "type");
    if (type == "thread.started")
    {
        const std::string threadId = JsonFields::String(record, "thread_id");
        if (!threadId.empty())
            turn.Events.OnSessionId(threadId);
    }
    else if (type == "item.completed")
    {
        ReadItem(JsonFields::Object(record, "item"), turn);
    }
    else if (type == "turn.completed")
    {
        turn.Completed = true;
        result.Outcome = TurnOutcome::Succeeded;
        const nlohmann::json& usage = JsonFields::Object(record, "usage");
        // input_tokens already includes cached_input_tokens.
        result.InputTokens = JsonFields::Count(usage, "input_tokens");
        result.OutputTokens = JsonFields::Count(usage, "output_tokens");
    }
    else if (type == "turn.failed" || type == "error")
    {
        std::string message = type == "error" ? JsonFields::String(record, "message")
                                              : JsonFields::String(JsonFields::Object(record, "error"), "message");
        turn.Completed = true;
        result.Outcome = TurnOutcome::Failed;
        result.Error = "Codex reported an error: " + (message.empty() ? std::string("no detail given") : message);
    }
}

void CodexSessionProvider::ReadItem(const nlohmann::json& item, TurnState& turn)
{
    const std::string type = JsonFields::String(item, "type");
    if (type == "agent_message")
    {
        // Each message arrives whole, as a block of its own.
        turn.TextBlocks.BeginBlock();
        const std::string_view appended = turn.TextBlocks.Append(turn.Result.Text, JsonFields::String(item, "text"));
        if (!appended.empty())
            turn.Events.OnTextDelta(appended);
    }
    else if (type != "error" && type != "reasoning" && !type.empty())
    {
        turn.Events.OnToolActivity({type, item.dump()});
    }
}

SetupStep CodexSessionProvider::CheckLogin(const CancelToken& cancel, SetupSurface surface) const
{
    const CommandOutput output = RunCommand({"login", "status"}, cancel);
    SetupStep step{.Name = std::string(kLoggedInStep), .State = SetupStepState::Failed, .Program = Executable(),
                   .ExitCode = output.ExitCode};
    if (!output.Failure.empty())
    {
        step.Found = output.Failure + ".";
        step.Fix = ProgramFix(surface);
        step.PicksProgram = true;
        return step;
    }
    // Only the program's own "Not logged in" answer is a missing login; any other failed status is not.
    if (output.ExitCode != 0)
    {
        constexpr std::string_view kNotLoggedInAnswer = "Not logged in";
        if (output.Stderr.find(kNotLoggedInAnswer) != std::string::npos ||
            output.Stdout.find(kNotLoggedInAnswer) != std::string::npos)
        {
            step.Found = std::string(kNotLoggedInFinding);
            step.Fix = TerminalFix("codex login", surface);
            return step;
        }
        step.Found =
            "\"codex login status\" printed no login status (exit code " + std::to_string(output.ExitCode) + ").";
        step.Fix = "Run \"codex login status\" in a terminal to see the error.";
        return step;
    }

    // Codex 0.162 prints the status on stderr. Never FirstOutput: the line can end in a
    // masked key.
    std::string_view line = FirstLine(output.Stdout);
    if (line.empty())
        line = FirstLine(output.Stderr);
    if (const std::size_t cut = line.find(" - "); cut != std::string_view::npos)
        line = line.substr(0, cut);
    step.State = SetupStepState::Passed;
    step.Found = line.empty() ? std::string("Logged in") : std::string(line);
    return step;
}

SetupStep CodexSessionProvider::CheckProgram(const CancelToken& cancel, SetupSurface surface) const
{
    constexpr std::string_view kCommand = "codex --version";
    const CommandOutput output = RunCommand({"--version"}, cancel);
    if (std::optional<SetupStep> failed = FailedProgramStep(output, kCommand, surface))
        return *std::move(failed);
    if (output.ExitCode != 0)
        return NotTheCliStep(output, surface);
    return {.Name = "Codex", .State = SetupStepState::Passed, .Found = output.FirstOutput + " at " + Executable() + ".",
            .Program = Executable(), .ExitCode = output.ExitCode, .FirstOutput = output.FirstOutput};
}

std::vector<std::filesystem::path> CodexSessionProvider::InstallFolders(const SearchRoots& roots) const
{
    std::vector<std::filesystem::path> folders = roots.SystemFolders;
    if (!roots.AppData.empty())
        folders.push_back(roots.AppData / "npm");
    if (roots.Home.empty())
        return folders;
    for (const char* extensions : kExtensionFolders)
        for (const std::filesystem::path& extension : SubfoldersNewestFirst(roots.Home / extensions))
            if (PathToUtf8(extension.filename()).starts_with(kExtensionPrefix))
                for (const std::filesystem::path& bin : SubfoldersNewestFirst(extension / "bin"))
                    folders.push_back(bin);
    return folders;
}

std::string CodexSessionProvider::VersionRefusal(const CommandOutput& output) const
{
    if (output.ExitCode == 0)
        return {};
    return "Exited with code " + std::to_string(output.ExitCode) + " for \"codex --version\": this is not Codex. Use " +
           ProgramToPick() + " instead.";
}

std::string CodexSessionProvider::ProgramToPick() const
{
#if defined(_WIN32)
    return "codex.exe (the native Codex program, not npm's codex.cmd)";
#else
    return "the codex program";
#endif
}

std::string CodexSessionProvider::InstallSource() const
{
    return "install the Codex CLI from github.com/openai/codex";
}

std::string CodexSessionProvider::InstallProgramText() const
{
    return "Install the Codex CLI from github.com/openai/codex";
}

std::string CodexSessionProvider::DesktopAppHint(bool) const
{
    return {};
}

ProviderCapabilities CodexSessionProvider::Capabilities() const
{
    ProviderCapabilities capabilities = CliSessionProvider::Capabilities();
    capabilities.ReadsProjectFiles = true;
    return capabilities;
}

CliSessionList CodexSessionProvider::ListSessions(const CancelToken& cancel) const
{
    return CliSessionFiles::ReadCodexSessions(DataDirectory("CODEX_HOME", ".codex"), WorkingDirectory(), cancel);
}

bool CodexSessionProvider::IsUnknownSessionError(std::string_view stderrTail) const
{
    return stderrTail.find("no rollout found for thread id") != std::string_view::npos;
}
} // namespace GameEngine
