#include "ClaudeSessionProvider.h"

#include "ClaudeUserContent.h"
#include "CliSessionFiles.h"
#include "JsonFields.h"
#include "PromptFiles/PromptFiles.h"

#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace
{
using Version = std::array<uint32_t, 3>;

// How `claude -p --resume <id>` 2.1.290 begins the message of an id it does not know.
constexpr std::string_view kUnknownSessionMessage = "No conversation found with session ID";

// "2.1.290 (Claude Code)" -> {2, 1, 290}; nullopt when the text does not start with
// three dot-separated numbers.
std::optional<Version> ParseVersion(std::string_view text)
{
    Version version{};
    const char* cursor = text.data();
    const char* end = text.data() + text.size();
    for (std::size_t part = 0; part < version.size(); ++part)
    {
        if (part > 0)
        {
            if (cursor == end || *cursor != '.')
                return std::nullopt;
            ++cursor;
        }
        const auto [next, error] = std::from_chars(cursor, end, version[part]);
        if (error != std::errc{})
            return std::nullopt;
        cursor = next;
    }
    return version;
}

std::string VersionText(const Version& version)
{
    return std::to_string(version[0]) + "." + std::to_string(version[1]) + "." + std::to_string(version[2]);
}

// The folders the Claude desktop app installs to: the per-user installer, the Microsoft
// Store package and the macOS bundle. Matched as path fragments, either separator.
bool IsUnderDesktopAppFolder(std::string_view executable)
{
    constexpr std::string_view kFolders[] = {"AnthropicClaude", "WindowsApps\\Claude", "WindowsApps/Claude",
                                             "Claude.app/"};
    for (std::string_view folder : kFolders)
        if (ContainsIgnoreCase(executable, folder))
            return true;
    return false;
}

constexpr const char* kDesktopAppSentence =
    "The Claude desktop app is a different program: it cannot run the editor's AI Assistant.";

constexpr std::string_view kUpdateCommand = "claude update";

// The version as Claude Code is named everywhere on the page: "Claude Code 2.1.290".
std::string ProgramVersionText(const Version& version)
{
    return "Claude Code " + VersionText(version);
}

// The system prompt's line for a turn whose images of the project go by their tags alone.
constexpr std::string_view kOpenProjectImagesLine =
    "An <image> tag that no image follows names an image file in the project by its path: open it with the Read "
    "tool to see it before you answer.";

// The permission mode that denies every call that would prompt; it also keeps a mode from the
// program's own settings from applying.
constexpr std::string_view kDenyPromptsMode = "dontAsk";
// The settings key under `permissions` that makes the file tools refuse reads outside the working
// folders, in every mode; a `true` from any source wins over the others.
constexpr std::string_view kBlockReadsOutsideKey = "blockReadsOutsideWorkingDirectories";
// The oldest Claude Code that has kBlockReadsOutsideKey.
constexpr Version kBlockReadsMinimumVersion = {2, 1, 257};
static_assert(Version{ClaudeSessionProvider::kMinimumVersion[0], ClaudeSessionProvider::kMinimumVersion[1],
                      ClaudeSessionProvider::kMinimumVersion[2]} >= kBlockReadsMinimumVersion,
              "every Claude Code the editor runs has the read bound's setting");

// The `--settings` value of a turn that opens project images: kBlockReadsOutsideKey on.
std::string ReadBoundSettings()
{
    const nlohmann::json settings = {{"permissions", {{std::string(kBlockReadsOutsideKey), true}}}};
    return settings.dump();
}
} // namespace

ProviderCapabilities ClaudeSessionProvider::Capabilities() const
{
    ProviderCapabilities capabilities = CliSessionProvider::Capabilities();
    capabilities.SendsImages = true;
    capabilities.OpensProjectImages = true;
    return capabilities;
}

std::string ClaudeSessionProvider::TurnInput(const AgentTurnRequest& request) const
{
    if (request.Images.empty())
        return request.UserText;
    const nlohmann::json message = {
        {"type", "user"}, {"message", {{"role", "user"}, {"content", ClaudeUserContent(request, Capabilities())}}}};
    // One line: the CLI reads stream-json input a line at a time.
    return message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
}

std::string ClaudeSessionProvider::TurnRefusal(const AgentTurnRequest& request, std::string_view input) const
{
    const ProviderCapabilities capabilities = Capabilities();
    for (const PromptFile& image : request.Images)
        if (!PromptFiles::SentAsBytes(image, capabilities))
            if (std::string refusal = PromptFiles::ProjectImageRefusal(image, WorkingDirectory()); !refusal.empty())
                return refusal;
    // Claude Code sends the stdin message to the Claude API, so the API's request limit bounds it.
    return ClaudeRequestRefusal(input.size(), capabilities);
}

bool ClaudeSessionProvider::OpensImages(const AgentTurnRequest& request) const
{
    const ProviderCapabilities capabilities = Capabilities();
    return std::any_of(request.Images.begin(), request.Images.end(),
                       [&capabilities](const PromptFile& image) { return !PromptFiles::SentAsBytes(image, capabilities); });
}

std::vector<std::string> ClaudeSessionProvider::TurnArguments(const AgentTurnRequest& request) const
{
    std::vector<std::string> arguments = {"-p", "--output-format", "stream-json", "--verbose",
                                          "--include-partial-messages"};
    if (!request.Images.empty())
    {
        arguments.push_back("--input-format");
        arguments.push_back("stream-json");
    }
    if (!request.SessionId.empty())
    {
        arguments.push_back("--resume");
        arguments.push_back(request.SessionId);
    }
    // Read is the only built-in tool, and only on a turn that names a project image by its path. Then the
    // mode denies each call that would prompt, and the setting refuses reads outside the project and the
    // folders that the user's, the organization's or a project settings file of the program add.
    const bool opensImages = OpensImages(request);
    arguments.insert(arguments.end(), {"--permission-prompts", "none", "--tools", opensImages ? "Read" : "",
                                       "--strict-mcp-config", "--system-prompt-snapshot", "off"});
    if (opensImages)
        arguments.insert(arguments.end(), {"--permission-mode", std::string(kDenyPromptsMode), "--settings",
                                           ReadBoundSettings()});
    if (request.Tools)
    {
        // The server comes from the editor's file alone (--strict-mcp-config). A listed tool runs
        // without a prompt; a call that needs no approval runs too, and any other call is denied
        // (--permission-prompts none).
        std::string allowed;
        for (const std::string& tool : request.Tools->ToolNames)
            allowed += (allowed.empty() ? "" : ",") + ("mcp__" + request.Tools->ServerName + "__" + tool);
        arguments.insert(arguments.end(),
                         {"--mcp-config", request.Tools->ConfigFile.string(), "--allowedTools", allowed});
    }
    if (!request.Model.empty())
    {
        arguments.push_back("--model");
        arguments.push_back(request.Model);
    }
    if (!request.Effort.empty())
    {
        arguments.push_back("--effort");
        arguments.push_back(request.Effort);
    }
    std::string systemPrompt = request.SystemPrompt;
    if (opensImages)
        systemPrompt += (systemPrompt.empty() ? "" : " ") + std::string(kOpenProjectImagesLine);
    if (!systemPrompt.empty())
    {
        arguments.push_back("--append-system-prompt");
        arguments.push_back(std::move(systemPrompt));
    }
    return arguments;
}

void ClaudeSessionProvider::ReadLine(std::string_view line, TurnState& turn) const
{
    // Lines that are not JSON objects (a CLI warning) carry nothing for the turn.
    const nlohmann::json record = nlohmann::json::parse(line, nullptr, false);
    if (!record.is_object())
        return;

    const std::string type = JsonFields::String(record, "type");
    if (type == "system" && JsonFields::String(record, "subtype") == "init")
    {
        const std::string sessionId = JsonFields::String(record, "session_id");
        if (!sessionId.empty())
            turn.Events.OnSessionId(sessionId);
        // The model the alias or the user's own setting resolved to.
        turn.Result.Model = JsonFields::String(record, "model");
    }
    else if (type == "stream_event")
    {
        ReadTextDelta(record, turn);
    }
    else if (type == "assistant")
    {
        ReadToolCalls(record, turn);
    }
    else if (type == "user")
    {
        ReadToolResults(record, turn);
    }
    else if (type == "result")
    {
        ReadResult(record, turn);
    }
}

void ClaudeSessionProvider::ReadToolCalls(const nlohmann::json& record, TurnState& turn)
{
    // The message's text was streamed already; only its tool calls are new here.
    const nlohmann::json& message = JsonFields::Object(record, "message");
    const auto content = message.find("content");
    if (content == message.end() || !content->is_array())
        return;
    for (const nlohmann::json& block : *content)
    {
        if (!block.is_object() || JsonFields::String(block, "type") != "tool_use")
            continue;
        turn.Events.OnToolActivity({JsonFields::String(block, "name"), JsonFields::Object(block, "input").dump(),
                                    JsonFields::String(block, "id")});
    }
}

// The first line of a tool_result's text (a string, or the first text block), at most
// kMaxErrorBytes and then ending in an ellipsis; empty when it carries no text. The call's
// row shows two lines of it and its Details the whole.
std::string ClaudeSessionProvider::FirstErrorLine(const nlohmann::json& toolResult)
{
    constexpr size_t kMaxErrorBytes = 4096;
    const auto content = toolResult.find("content");
    std::string text;
    if (content != toolResult.end() && content->is_string())
        text = content->get<std::string>();
    else if (content != toolResult.end() && content->is_array())
        for (const nlohmann::json& part : *content)
            if (part.is_object() && JsonFields::String(part, "type") == "text")
            {
                text = JsonFields::String(part, "text");
                break;
            }
    text = text.substr(0, text.find('\n'));
    if (text.size() > kMaxErrorBytes)
    {
        size_t end = kMaxErrorBytes;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
            --end;
        text.resize(end);
        text += "\xE2\x80\xA6";
    }
    return text;
}

void ClaudeSessionProvider::ReadToolResults(const nlohmann::json& record, TurnState& turn)
{
    const nlohmann::json& message = JsonFields::Object(record, "message");
    const auto content = message.find("content");
    if (content == message.end() || !content->is_array())
        return;
    for (const nlohmann::json& block : *content)
    {
        if (!block.is_object() || JsonFields::String(block, "type") != "tool_result")
            continue;
        const auto isError = block.find("is_error");
        if (isError != block.end() && isError->is_boolean() && isError->get<bool>())
            turn.Events.OnToolFailed({JsonFields::String(block, "tool_use_id"), false, FirstErrorLine(block)});
    }
}

void ClaudeSessionProvider::ReadResult(const nlohmann::json& record, TurnState& turn)
{
    TurnResult& result = turn.Result;
    turn.Completed = true;
    if (const auto cost = record.find("total_cost_usd"); cost != record.end() && cost->is_number())
        result.CostUsd = cost->get<double>();
    result.ModelRoundTrips = static_cast<uint32_t>(JsonFields::Count(record, "num_turns"));
    const nlohmann::json& usage = JsonFields::Object(record, "usage");
    result.InputTokens = JsonFields::Count(usage, "input_tokens") +
                         JsonFields::Count(usage, "cache_creation_input_tokens") +
                         JsonFields::Count(usage, "cache_read_input_tokens");
    result.OutputTokens = JsonFields::Count(usage, "output_tokens");
    if (const auto denials = record.find("permission_denials"); denials != record.end() && denials->is_array())
    {
        result.PermissionDenials = static_cast<uint32_t>(denials->size());
        // A call the CLI refused itself: its tool_result already reported it as an error.
        for (const nlohmann::json& denial : *denials)
            if (denial.is_object())
                if (std::string callId = JsonFields::String(denial, "tool_use_id"); !callId.empty())
                    turn.Events.OnToolFailed({std::move(callId), true, {}});
    }

    if (const auto isError = record.find("is_error"); isError != record.end() && isError->is_boolean() && isError->get<bool>())
    {
        // A turn that never ran (an unknown --resume id) has no result text; its
        // message is the first of `errors`.
        std::string detail = JsonFields::String(record, "result");
        if (const auto errors = record.find("errors");
            detail.empty() && errors != record.end() && errors->is_array() && !errors->empty() &&
            errors->front().is_string())
            detail = errors->front().get<std::string>();
        if (detail.empty())
            detail = JsonFields::String(record, "subtype");
        result.SessionNotFound = detail.starts_with(kUnknownSessionMessage);
        result.Outcome = TurnOutcome::Failed;
        result.Error = "Claude Code reported an error: " + (detail.empty() ? std::string("no detail given") : detail);
        return;
    }

    result.Outcome = TurnOutcome::Succeeded;
    // A reply that streamed no deltas still arrives whole in the result.
    if (result.Text.empty())
    {
        result.Text = JsonFields::String(record, "result");
        if (!result.Text.empty())
            turn.Events.OnTextDelta(result.Text);
    }
}

SetupStep ClaudeSessionProvider::CheckLogin(const CancelToken& cancel, SetupSurface surface) const
{
    const CommandOutput output = RunCommand({"auth", "status"}, cancel);
    SetupStep step{.Name = std::string(kLoggedInStep), .State = SetupStepState::Failed, .Program = Executable(),
                   .ExitCode = output.ExitCode};
    if (!output.Failure.empty())
    {
        step.Found = output.Failure + ".";
        step.Fix = ProgramFix(surface);
        step.PicksProgram = true;
        return step;
    }

    // Never FirstOutput: the status holds the account's email and organization.
    const nlohmann::json status = nlohmann::json::parse(output.Stdout, nullptr, false);
    if (!status.is_object())
    {
        step.Found =
            "\"claude auth status\" printed no login status (exit code " + std::to_string(output.ExitCode) + ").";
        step.Fix = "Run \"claude auth status\" in a terminal to see the error.";
        return step;
    }

    const auto loggedIn = status.find("loggedIn");
    if (loggedIn == status.end() || !loggedIn->is_boolean() || !loggedIn->get<bool>())
    {
        step.Found = std::string(kNotLoggedInFinding);
        step.Fix = TerminalFix("claude auth login", surface);
        return step;
    }

    // Only the method: the same output holds the account's email and organization.
    std::string method = JsonFields::String(status, "authMethod");
    if (method.empty())
        method = "unknown";
    step.State = SetupStepState::Passed;
    step.Found = method == "claude.ai" ? "Logged in (claude.ai)."
                                       : "Logged in (" + method + "): turns are billed through that credential.";
    return step;
}

SetupStep ClaudeSessionProvider::CheckProgram(const CancelToken& cancel, SetupSurface surface) const
{
    constexpr std::string_view kCommand = "claude --version";
    const CommandOutput output = RunCommand({"--version"}, cancel);
    if (std::optional<SetupStep> failed = FailedProgramStep(output, kCommand, surface))
        return *std::move(failed);

    const std::optional<Version> version = ParseVersion(output.FirstOutput);
    if (!version)
        return NotTheCliStep(output, surface);

    SetupStep step{.Name = "Claude Code", .State = SetupStepState::Passed, .Program = Executable(),
                   .ExitCode = output.ExitCode,
                   .FirstOutput = output.FirstOutput};
    step.Found = ProgramVersionText(*version) + " at " + Executable() + ".";
    const Version minimum = {kMinimumVersion[0], kMinimumVersion[1], kMinimumVersion[2]};
    if (*version < minimum)
    {
        step.State = SetupStepState::Failed;
        // The setup page states the minimum once, above the steps.
        step.Fix = TerminalFix(kUpdateCommand, surface);
        if (surface != SetupSurface::SettingsPage)
            step.Fix = "Needs " + ProgramVersionText(minimum) + " or later. " + step.Fix;
    }
    return step;
}

std::vector<std::filesystem::path> ClaudeSessionProvider::InstallFolders(const SearchRoots& roots) const
{
    std::vector<std::filesystem::path> folders;
    if (!roots.Home.empty())
    {
        folders.push_back(roots.Home / ".local" / "bin");
        folders.push_back(roots.Home / ".claude" / "local");
    }
    folders.insert(folders.end(), roots.SystemFolders.begin(), roots.SystemFolders.end());
    if (!roots.AppData.empty())
        folders.push_back(roots.AppData / "npm");
    return folders;
}

std::string ClaudeSessionProvider::VersionRefusal(const CommandOutput& output) const
{
    const std::optional<Version> version = ParseVersion(output.FirstOutput);
    if (!version)
        return "Answered something else for \"claude --version\": this is not Claude Code. Use " + ProgramToPick() +
               " instead.";
    const Version minimum = {kMinimumVersion[0], kMinimumVersion[1], kMinimumVersion[2]};
    return *version < minimum ? "Older than " + VersionText(minimum) + ". Run \"" + std::string(kUpdateCommand) +
                                    "\" in a terminal, then click Find it again."
                              : std::string();
}

std::string ClaudeSessionProvider::CandidateVersion(const CommandOutput& output) const
{
    const std::optional<Version> version = ParseVersion(output.FirstOutput);
    return version ? ProgramVersionText(*version) : CliSessionProvider::CandidateVersion(output);
}

std::string ClaudeSessionProvider::OtherAppAt(std::string_view path) const
{
    return IsUnderDesktopAppFolder(path) ? std::string(kDesktopAppSentence) : std::string();
}

std::string ClaudeSessionProvider::ProgramToPick() const
{
#if defined(_WIN32)
    return "Claude Code's claude.exe";
#else
    return "Claude Code's claude program";
#endif
}

std::string ClaudeSessionProvider::InstallSource() const
{
    return "install Claude Code from claude.com/claude-code";
}

std::string ClaudeSessionProvider::InstallProgramText() const
{
    return "Install Claude Code from claude.com/claude-code";
}

std::string ClaudeSessionProvider::DesktopAppHint(bool printedNothing) const
{
    if (!printedNothing && !IsUnderDesktopAppFolder(Executable()))
        return {};
    return kDesktopAppSentence;
}

CliSessionList ClaudeSessionProvider::ListSessions(const CancelToken& cancel) const
{
    return CliSessionFiles::ReadClaudeSessions(DataDirectory("CLAUDE_CONFIG_DIR", ".claude"), WorkingDirectory(),
                                               cancel);
}

void ClaudeSessionProvider::ReadTextDelta(const nlohmann::json& record, TurnState& turn)
{
    const nlohmann::json& event = JsonFields::Object(record, "event");
    const std::string type = JsonFields::String(event, "type");
    std::string text;
    if (type == "content_block_start")
    {
        // A text block after another (the text after a tool call, in the same message or the
        // next) is a paragraph of its own.
        const nlohmann::json& block = JsonFields::Object(event, "content_block");
        if (JsonFields::String(block, "type") != "text")
            return;
        turn.TextBlocks.BeginBlock();
        text = JsonFields::String(block, "text");
    }
    else if (type == "content_block_delta")
    {
        const nlohmann::json& delta = JsonFields::Object(event, "delta");
        if (JsonFields::String(delta, "type") != "text_delta")
            return;
        text = JsonFields::String(delta, "text");
    }
    const std::string_view appended = turn.TextBlocks.Append(turn.Result.Text, text);
    if (!appended.empty())
        turn.Events.OnTextDelta(appended);
}
} // namespace GameEngine
