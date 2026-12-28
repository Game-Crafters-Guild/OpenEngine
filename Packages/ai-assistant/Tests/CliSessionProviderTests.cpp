#include "PromptFiles/PromptFiles.h"
#include "Providers/CancelToken.h"
#include "Providers/ClaudeSessionProvider.h"
#include "Providers/ClaudeUserContent.h"
#include "Providers/CodexSessionProvider.h"
#include "RecordingTurnEvents.h"
#include "ScopedEnvironmentVariable.h"

#include "LogCapture.h"
#include "Platform/Shell.h"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace GameEngine
{
namespace
{
using namespace std::chrono_literals;

// The redacted recordings (one real stdout stream of each CLI, session ids replaced,
// paths and account data removed) and the fake CLI that replays them are staged
// beside this executable.
std::filesystem::path TestDirectory()
{
    return Platform::GetExecutablePath().parent_path();
}

std::string FakeCli()
{
#if defined(_WIN32)
    return (TestDirectory() / "FakeAgentCli.exe").string();
#else
    return (TestDirectory() / "FakeAgentCli").string();
#endif
}

std::string Fixture(const char* name)
{
    return (TestDirectory() / "AgentCliFixtures" / name).string();
}

AgentTurnRequest Request(std::string userText)
{
    AgentTurnRequest request;
    request.UserText = std::move(userText);
    return request;
}

constexpr const char* kFixtureSession = "00000000-0000-4000-8000-000000000001";

// The program each fix names, by its file name on this platform.
#if defined(_WIN32)
const std::string kClaudeToPick = "Claude Code's claude.exe";
const std::string kCodexToPick = "codex.exe (the native Codex program, not npm's codex.cmd)";
#else
const std::string kClaudeToPick = "Claude Code's claude program";
const std::string kCodexToPick = "the codex program";
#endif

// The panel's fix for a wrong or missing Claude Code: the place of the field first.
const std::string kClaudePanelFix = "The Claude Code executable field is in Settings > AI Assistant: pick " +
                                    kClaudeToPick + " there, or install Claude Code from claude.com/claude-code.";
} // namespace

TEST(CliSessionProviderTests, ClaudeTurnArgumentsAreTheDesignCommandLine)
{
    const ClaudeSessionProvider provider("claude", {});
    AgentTurnRequest request = Request("hello");
    request.SessionId = "session-1";
    request.Model = "opus";
    request.Effort = "high";
    request.SystemPrompt = "Be brief.";

    const std::vector<std::string> expected = {
        "-p", "--output-format", "stream-json", "--verbose", "--include-partial-messages", "--resume", "session-1",
        "--permission-prompts", "none", "--tools", "", "--strict-mcp-config", "--system-prompt-snapshot", "off",
        "--model", "opus", "--effort", "high", "--append-system-prompt", "Be brief."};
    EXPECT_EQ(provider.TurnArguments(request), expected);
}

TEST(CliSessionProviderTests, CodexTurnArgumentsPutTheExecOptionsBeforeResume)
{
    const CodexSessionProvider provider("codex", "C:/Project");
    AgentTurnRequest request = Request("hello");
    request.SessionId = "thread-1";

    const std::vector<std::string> expected = {
        "exec", "--json", "--skip-git-repo-check", "-C", std::filesystem::path("C:/Project").string(),
        "-s", "read-only", "resume", "thread-1", "-"};
    EXPECT_EQ(provider.TurnArguments(request), expected);
}

TEST(CliSessionProviderTests, RecordedClaudeTurnYieldsTheSessionIdTheDeltasInOrderAndTheAccounting)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "replay");
    const std::string fixture = Fixture("claude-turn.stdout");
    ScopedEnvironmentVariable replay("FAKE_AGENT_CLI_REPLAY", fixture.c_str());
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("Describe blue in two sentences."), events, cancel);

    const std::string reply = "Blue is the color of a clear daytime sky and deep ocean water. It is often "
                              "associated with calm, trust, and stability.";
    const std::vector<std::string> expected = {
        std::string("session:") + kFixtureSession, "delta:Blue is the color of a", "delta: clear da",
        "delta:ytime sky and de", "delta:ep ocean water", "delta:. It is", "delta: often associ",
        "delta:ated with calm, tr", "delta:ust, and stability.", "finished:" + reply};
    EXPECT_EQ(events.Log, expected);
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Succeeded);
    EXPECT_EQ(events.Result.Model, "claude-fable-5-1") << "the model the init record names";
    EXPECT_DOUBLE_EQ(events.Result.CostUsd, 0.08598599999999999);
    EXPECT_EQ(events.Result.ModelRoundTrips, 1u);
    EXPECT_EQ(events.Result.InputTokens, 2u + 4189u + 544u);
    EXPECT_EQ(events.Result.OutputTokens, 41u);
    EXPECT_EQ(events.Result.PermissionDenials, 0u);
}

TEST(CliSessionProviderTests, RecordedCodexTurnYieldsTheThreadIdTheMessageAndTheUsageAndSkipsWarnings)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "replay");
    const std::string fixture = Fixture("codex-turn.stdout");
    ScopedEnvironmentVariable replay("FAKE_AGENT_CLI_REPLAY", fixture.c_str());
    CodexSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("Describe blue in two sentences."), events, cancel);

    const std::string reply = "Blue is the color of a clear sky. It often feels calm and peaceful.";
    const std::vector<std::string> expected = {std::string("session:") + kFixtureSession, "delta:" + reply,
                                               "finished:" + reply};
    EXPECT_EQ(events.Log, expected);
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Succeeded);
    EXPECT_EQ(events.Result.InputTokens, 15868u);
    EXPECT_EQ(events.Result.OutputTokens, 63u);
}

// The recorded answer of `claude -p --resume <unknown id>`: no init, a result with no
// text and the message in `errors`.
TEST(CliSessionProviderTests, AnUnknownClaudeSessionFailsTheTurnWithTheClisMessage)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "replay");
    const std::string fixture = Fixture("claude-dead-session.stdout");
    ScopedEnvironmentVariable replay("FAKE_AGENT_CLI_REPLAY", fixture.c_str());
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_EQ(events.Log, std::vector<std::string>{"finished:"}) << "no session is reported";
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_EQ(events.Result.Error, "Claude Code reported an error: No conversation found with session ID: "
                                   "00000000-0000-4000-8000-000000000009");
    EXPECT_TRUE(events.Result.SessionNotFound);
}

// The recorded answer of `claude -p --model not-a-model` (claude 2.1.296): an init, the
// error as a synthetic assistant message and a failed result carrying the same text.
TEST(CliSessionProviderTests, AnUnknownModelFailsTheTurnWithTheClisMessage)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "replay");
    const std::string fixture = Fixture("claude-unknown-model.stdout");
    ScopedEnvironmentVariable replay("FAKE_AGENT_CLI_REPLAY", fixture.c_str());
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    AgentTurnRequest request = Request("hello");
    request.Model = "not-a-model";
    provider.RunTurn(request, events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_EQ(events.Result.Error, "Claude Code reported an error: There's an issue with the selected model "
                                   "(not-a-model). It may not exist or you may not have access to it. Run "
                                   "--model to pick a different model.");
    EXPECT_FALSE(events.Result.SessionNotFound);
}

// `codex exec resume <unknown id>` prints no record; its stderr says the thread is unknown.
TEST(CliSessionProviderTests, AnUnknownCodexThreadFailsTheTurnAsSessionNotFound)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "unknown-thread");
    CodexSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;
    AgentTurnRequest request = Request("hello");
    request.SessionId = "00000000-0000-4000-8000-000000000009";

    provider.RunTurn(request, events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_NE(events.Result.Error.find("no rollout found for thread id"), std::string::npos) << events.Result.Error;
    EXPECT_TRUE(events.Result.SessionNotFound);
}

TEST(CliSessionProviderTests, ThePromptGoesOnStdin)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "echo");
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("a prompt with spaces"), events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Succeeded);
    EXPECT_EQ(events.Result.Text, "stdin=a prompt with spaces");
}

TEST(CliSessionProviderTests, TheChildEnvironmentHoldsNoKeyVariableButKeepsTheRest)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "env");
    ScopedEnvironmentVariable anthropicKey("ANTHROPIC_API_KEY", "fixture-anthropic-key");
    ScopedEnvironmentVariable anthropicToken("ANTHROPIC_AUTH_TOKEN", "fixture-anthropic-token");
    ScopedEnvironmentVariable codexKey("CODEX_API_KEY", "fixture-codex-key");
    ScopedEnvironmentVariable openAiKey("OPENAI_API_KEY", "fixture-openai-key");
    ScopedEnvironmentVariable unrelated("FAKE_AGENT_CLI_UNRELATED", "kept");
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Succeeded) << events.Result.Error;
    EXPECT_EQ(events.Result.Text, "ANTHROPIC_API_KEY unset; ANTHROPIC_AUTH_TOKEN unset; CODEX_API_KEY unset; "
                                  "OPENAI_API_KEY unset; FAKE_AGENT_CLI_UNRELATED=kept");
}

TEST(CliSessionProviderTests, CancellingMidStreamStopsTheTurnAndKeepsTheText)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "stall");
    ClaudeSessionProvider provider(FakeCli(), {});
    CancelToken cancel;

    // Cancels as soon as the first delta arrives; the fake then sleeps 30 s.
    class CancellingEvents final : public RecordingTurnEvents
    {
    public:
        explicit CancellingEvents(CancelToken& token) : m_Token(token) {}
        void OnTextDelta(std::string_view text) override
        {
            RecordingTurnEvents::OnTextDelta(text);
            m_Token.Cancel();
        }

    private:
        CancelToken& m_Token;
    } events(cancel);

    const auto start = std::chrono::steady_clock::now();
    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_LT(std::chrono::steady_clock::now() - start, 20s);
    EXPECT_EQ(events.FinishedCount, 1);
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Stopped);
    EXPECT_EQ(events.Result.Text, "first");
}

TEST(CliSessionProviderTests, StoppingDuringTheVersionCheckStopsTheTurn)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "slow-version");
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    // The fake sleeps 60 s before answering `--version`.
    std::thread stopper([&cancel]
    {
        std::this_thread::sleep_for(200ms);
        cancel.Cancel();
    });
    const auto start = std::chrono::steady_clock::now();
    provider.RunTurn(Request("hello"), events, cancel);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    stopper.join();

    EXPECT_LT(elapsed, 10s);
    EXPECT_EQ(events.FinishedCount, 1);
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Stopped) << events.Result.Error;
}

TEST(CliSessionProviderTests, AVersionCheckThatDoesNotAnswerFailsTheTurnWithTheFix)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "slow-version");
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    const auto start = std::chrono::steady_clock::now();
    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_LT(std::chrono::steady_clock::now() - start, 40s);
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_TRUE(events.Result.NotReady);
    EXPECT_EQ(events.Result.Error, "The program at " + FakeCli() +
                                       " did not answer \"claude --version\" within 20 s. If this is Claude Code, "
                                       "run \"claude --version\" in a terminal to see what it waits for. " +
                                       kClaudePanelFix);
}

TEST(CliSessionProviderTests, ACliThatExitsBeforeItsResultFailsTheTurnWithItsMessageAndKeepsTheText)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "exit-early");
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_EQ(events.Result.Error, "Claude Code exited with code 3 before finishing the reply: fixture failure");
    EXPECT_EQ(events.Result.Text, "partial");
}

// The program echoes each tool result, so a long line in a turn that completes leaves the reply
// whole, with no note, and goes to the log; a turn whose end never arrived still fails.
TEST(CliSessionProviderTests, AnOverlongLineIsLoggedForACompletedTurnAndFailsOneThatDidNotEnd)
{
    ClaudeSessionProvider provider(FakeCli(), {});
    CancelToken cancel;
    {
        std::vector<std::string> lines;
        ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "overlong");
        RecordingTurnEvents events;
        {
            const TestLog::ScopedLogCapture capture(&lines);
            provider.RunTurn(Request("hello"), events, cancel);
        }
        EXPECT_EQ(events.Result.Outcome, TurnOutcome::Succeeded) << events.Result.Error;
        EXPECT_TRUE(events.Result.Note.empty()) << events.Result.Note;
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "Claude Code printed 1 line(s) longer than 1048576 bytes"), 1u);
    }
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "overlong-unfinished");
    RecordingTurnEvents events;
    provider.RunTurn(Request("hello"), events, cancel);
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_EQ(events.Result.Error, "The reply exceeded 1 MiB in one line, so it could not be read whole.");
}

TEST(CliSessionProviderTests, AClaudeOlderThanTheFloorIsRefusedWithTheFix)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "version 2.1.200");
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("hello"), events, cancel);

    const std::vector<std::string> expected = {"finished:"};
    EXPECT_EQ(events.Log, expected);
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_TRUE(events.Result.NotReady);
    EXPECT_EQ(events.Result.Error, "Claude Code 2.1.200 at " + FakeCli() +
                                       ". Needs Claude Code 2.1.259 or later. Run \"claude update\" in a "
                                       "terminal, then send the prompt again.");
}

// Issue #6287: a program that prints nothing and exits 0 (the desktop app picked by
// mistake) is named as not Claude Code, with what it printed and the fix.
TEST(CliSessionProviderTests, AProgramThatPrintsNothingIsRefusedAsNotClaudeCode)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "silent");
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_TRUE(events.Result.NotReady);
    const std::string verdict = "This program is not Claude Code: " + FakeCli() + " answered nothing when asked for its version.";
    EXPECT_EQ(events.Result.Error.rfind(verdict, 0), 0u) << events.Result.Error;
    EXPECT_NE(events.Result.Error.find(kClaudePanelFix), std::string::npos) << events.Result.Error;
    // The panel has no Browse button.
    EXPECT_EQ(events.Result.Error.find("Browse"), std::string::npos) << events.Result.Error;
}

TEST(CliSessionProviderTests, AMissingExecutableIsRefusedWithTheFix)
{
    ClaudeSessionProvider provider((TestDirectory() / "NoSuchAgentCli.exe").string(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_NE(events.Result.Error.find("claude.com/claude-code"), std::string::npos) << events.Result.Error;
    EXPECT_EQ(events.Result.Error.find("set its path"), std::string::npos) << events.Result.Error;
}

#if defined(_WIN32)
// The panel's look at open finds a bare name typed with or without ".exe", and starts nothing.
TEST(CliSessionProviderTests, TheLookAtOpenFindsABareNameWithOrWithoutItsExtension)
{
    const std::vector<std::filesystem::path> folders = {TestDirectory()};
    for (const char* name : {"FakeAgentCli", "FakeAgentCli.exe", "FAKEAGENTCLI.EXE"})
    {
        const ClaudeSessionProvider provider(name, {});
        const std::optional<SetupStep> problem = provider.FindSetupProblemWithoutRunning(folders);
        EXPECT_FALSE(problem.has_value()) << name << ": " << (problem ? problem->Found : std::string());
    }
}
#endif

// Only Windows runs .cmd and .bat files through cmd.exe; elsewhere the name is an ordinary file's.
TEST(CliSessionProviderTests, ACommandScriptIsRefusedWithTheFixOnlyOnWindows)
{
    const std::string script = (TestDirectory() / "claude.CMD").string();
    ClaudeSessionProvider provider(script, {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
#if defined(_WIN32)
    EXPECT_EQ(events.Result.Error, script + " is a command script, which the editor does not run. " + kClaudePanelFix);
#else
    EXPECT_EQ(events.Result.Error.find("command script"), std::string::npos) << events.Result.Error;
#endif
}

TEST(CliSessionProviderTests, TheCodexFixNamesTheProgramToPickAndWhereToGetIt)
{
    const std::string missing = (TestDirectory() / "NoSuchAgentCli.exe").string();
    const CancelToken cancel;

    const SetupStatus page = CodexSessionProvider(missing, {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
    const SetupStatus panel = CodexSessionProvider(missing, {}).CheckSetup(cancel, SetupSurface::Panel, {});

    ASSERT_FALSE(page.Steps.empty());
    ASSERT_FALSE(panel.Steps.empty());
    EXPECT_EQ(page.Steps[0].Fix,
              "Click Find it or Browse to pick " + kCodexToPick +
                  ", or install the Codex CLI from github.com/openai/codex.");
    EXPECT_EQ(panel.Steps[0].Fix, "The Codex executable field is in Settings > AI Assistant: pick " + kCodexToPick +
                                      " there, or install the Codex CLI from github.com/openai/codex.");
}

TEST(CliSessionProviderTests, LoginStepsShowTheMethodAndNeverTheAccountOrAKey)
{
    const CancelToken cancel;
    {
        ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "");
        const SetupStatus claude = ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
        ASSERT_EQ(claude.Steps.size(), 2u);
        EXPECT_EQ(claude.Steps[1].State, SetupStepState::Passed);
        EXPECT_EQ(claude.Steps[1].Found, "Logged in (claude.ai).");
        EXPECT_TRUE(claude.Steps[1].FirstOutput.empty());

        const SetupStatus codex = CodexSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
        ASSERT_EQ(codex.Steps.size(), 2u);
        EXPECT_EQ(codex.Steps[1].State, SetupStepState::Passed);
        EXPECT_EQ(codex.Steps[1].Found, "Logged in using an API key");
        EXPECT_TRUE(codex.Steps[1].FirstOutput.empty());
    }
    {
        ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "logged-out");
        const SetupStatus codex = CodexSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
        ASSERT_EQ(codex.Steps.size(), 2u);
        EXPECT_EQ(codex.Steps[1].State, SetupStepState::Failed);
        EXPECT_EQ(codex.Steps[1].Found, "Signed out.");
        EXPECT_EQ(codex.Steps[1].Fix, "Run \"codex login\" in a terminal, then click Check again.");
    }
}

// Codex's login status reads as a missing login only when the program says "Not logged in"; another
// failed status is not a missing login, and its fix is to run the command in a terminal.
TEST(CliSessionProviderTests, CodexReadsNotLoggedInOnlyWhenTheProgramSaysSo)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "no-login-status");
    const CancelToken cancel;

    const SetupStatus codex = CodexSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});

    ASSERT_EQ(codex.Steps.size(), 2u);
    EXPECT_EQ(codex.Steps[1].State, SetupStepState::Failed);
    EXPECT_EQ(codex.Steps[1].Found, "\"codex login status\" printed no login status (exit code 1).");
    EXPECT_EQ(codex.Steps[1].Fix, "Run \"codex login status\" in a terminal to see the error.");
}

TEST(CliSessionProviderTests, TheLoginCheckRunsWithoutTheKeySoItReportsTheLogin)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "");
    ScopedEnvironmentVariable key("ANTHROPIC_API_KEY", "fixture-anthropic-key");
    const CancelToken cancel;

    const SetupStatus claude = ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});

    ASSERT_EQ(claude.Steps.size(), 2u);
    EXPECT_EQ(claude.Steps[1].State, SetupStepState::Passed);
    EXPECT_EQ(claude.Steps[1].Found, "Logged in (claude.ai).");
}

TEST(CliSessionProviderTests, CheckSetupFailsAProgramThatPrintsNothingAndLeavesTheLoginWaiting)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "silent");
    const CancelToken cancel;

    const SetupStatus status = ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});

    ASSERT_EQ(status.Steps.size(), 2u);
    const SetupStep& program = status.Steps[0];
    EXPECT_EQ(program.Name, "Claude Code");
    EXPECT_EQ(program.State, SetupStepState::Failed);
    EXPECT_EQ(program.Program, FakeCli());
    EXPECT_TRUE(program.FirstOutput.empty());
    EXPECT_EQ(program.Found,
              "This program is not Claude Code: " + FakeCli() + " answered nothing when asked for its version.");
    EXPECT_EQ(program.ExitCode, 0);
    EXPECT_EQ(program.Fix.rfind("Click Find it or Browse", 0), 0u) << program.Fix;
    EXPECT_NE(program.Fix.find("The Claude desktop app is a different program"), std::string::npos) << program.Fix;
    EXPECT_EQ(status.Steps[1].State, SetupStepState::Waiting);
    EXPECT_FALSE(status.Ready());
}

// Support reads a failed check from the editor log: one line per step, with the program,
// its exit code and what it printed, and never the account a login step read.
TEST(CliSessionProviderTests, CheckSetupLogsEachStepWithoutTheAccountOrAKey)
{
    const CancelToken cancel;
    std::vector<std::string> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines);
        Logger::Log::Info("capture is live");
        {
            ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "silent");
            ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
        }
        {
            ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "");
            ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
            CodexSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
        }
    }

    ASSERT_EQ(TestLog::CountLinesContaining(lines, "capture is live"), 1u);
    EXPECT_EQ(TestLog::FirstLineContaining(lines, "AI Assistant setup: Claude Code: failed"),
              "AI Assistant setup: Claude Code: failed (program '" + FakeCli() +
                  "', exit code 0, first output ''). This program is not Claude Code: " + FakeCli() +
                  " answered nothing when asked for its version.");
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AI Assistant setup: Logged in: waiting"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "exit code -1"), 0u);
    EXPECT_EQ(TestLog::FirstLineContaining(lines, "AI Assistant setup: Logged in: passed"),
              "AI Assistant setup: Logged in: passed (program '" + FakeCli() +
                  "', exit code 0, first output ''). Logged in (claude.ai).");
    for (const char* secret : {"user@example.com", "Example Org", "org-fixture", "sk-proj"})
        EXPECT_EQ(TestLog::CountLinesContaining(lines, secret), 0u) << secret;
}

TEST(CliSessionProviderTests, CheckSetupFailsAClaudeBelowTheMinimumAndPassesOneAtIt)
{
    const CancelToken cancel;
    {
        ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "version 2.1.258");
        const SetupStatus status = ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
        ASSERT_EQ(status.Steps.size(), 2u);
        EXPECT_EQ(status.Steps[0].State, SetupStepState::Failed);
        EXPECT_EQ(status.Steps[0].FirstOutput, "2.1.258 (Claude Code)");
        EXPECT_EQ(status.Steps[0].Fix, "Run \"claude update\" in a terminal, then click Check again.");
        EXPECT_EQ(status.Steps[1].State, SetupStepState::Waiting);
    }
    {
        ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "version 2.1.259");
        const SetupStatus status = ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});
        ASSERT_EQ(status.Steps.size(), 2u);
        EXPECT_EQ(status.Steps[0].State, SetupStepState::Passed);
        EXPECT_EQ(status.Steps[0].Found, "Claude Code 2.1.259 at " + FakeCli() + ".");
        EXPECT_TRUE(status.Steps[0].Fix.empty());
        EXPECT_TRUE(status.Ready());
    }
}

TEST(CliSessionProviderTests, CheckSetupFailsALoggedOutClaudeWithTheLoginCommand)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "logged-out");
    const CancelToken cancel;

    const SetupStatus status = ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});

    ASSERT_EQ(status.Steps.size(), 2u);
    EXPECT_EQ(status.Steps[0].State, SetupStepState::Passed);
    EXPECT_EQ(status.Steps[1].Name, "Logged in");
    EXPECT_EQ(status.Steps[1].State, SetupStepState::Failed);
    EXPECT_EQ(status.Steps[1].Found, "Signed out.");
    EXPECT_EQ(status.Steps[1].Fix, "Run \"claude auth login\" in a terminal, then click Check again.");
    EXPECT_EQ(status.FirstProblem(), &status.Steps[1]);
}

// The panel's setup notice has a Check of its own, so its login fix names it; a refused prompt
// names the next prompt.
TEST(CliSessionProviderTests, TheLoginFixNamesTheCheckOfThePlaceItShowsIn)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "logged-out");
    const CancelToken cancel;

    const SetupStatus notice = ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::PanelNotice, {});
    const SetupStatus reply = ClaudeSessionProvider(FakeCli(), {}).CheckSetup(cancel, SetupSurface::Panel, {});

    ASSERT_EQ(notice.Steps.size(), 2u);
    ASSERT_EQ(reply.Steps.size(), 2u);
    EXPECT_EQ(notice.Steps[1].Fix, "Run \"claude auth login\" in a terminal, then click Check setup.");
    EXPECT_EQ(reply.Steps[1].Fix, "Run \"claude auth login\" in a terminal, then send the prompt again.");
}

// The panel's notice offers Open settings and Check setup: its fix for a missing program names both.
TEST(CliSessionProviderTests, TheNoticesFixForAMissingProgramNamesOpenSettingsAndCheckSetup)
{
    const std::string missing = (TestDirectory() / "NoSuchAgentCli.exe").string();
    const CancelToken cancel;

    const SetupStatus status = ClaudeSessionProvider(missing, {}).CheckSetup(cancel, SetupSurface::PanelNotice, {});

    ASSERT_FALSE(status.Steps.empty());
    EXPECT_EQ(status.Steps[0].Found, "Claude Code is not at " + missing + ".");
    EXPECT_EQ(status.Steps[0].Fix,
              "Click Open settings to find it, or install Claude Code from claude.com/claude-code, then click Check setup.");
}

TEST(CliSessionProviderTests, CheckSetupNamesTheInstallForAMissingExecutableAndNotThePageItIsOn)
{
    const std::string missing = (TestDirectory() / "NoSuchAgentCli.exe").string();
    const CancelToken cancel;

    const SetupStatus status = ClaudeSessionProvider(missing, {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});

    ASSERT_EQ(status.Steps.size(), 2u);
    const SetupStep& program = status.Steps[0];
    EXPECT_EQ(program.State, SetupStepState::Failed);
    EXPECT_EQ(program.Found, "Claude Code is not at " + missing + ".");
    EXPECT_EQ(program.Fix,
              "Click Find it or Browse to pick " + kClaudeToPick + ", or install Claude Code from claude.com/claude-code.");
    EXPECT_EQ(program.Found.find("Settings"), std::string::npos);
    EXPECT_EQ(status.Steps[1].State, SetupStepState::Waiting);
}

// The settings page shows each step as it ends: the check hands every step to the sink in
// check order, a step that waits on a failed one included, and returns the same steps.
TEST(CliSessionProviderTests, CheckSetupHandsEachStepToTheSinkAsItEnds)
{
    const CancelToken cancel;
    for (const std::string& program : {FakeCli(), (TestDirectory() / "NoSuchAgentCli.exe").string()})
    {
        ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "");
        std::vector<std::string> published;
        const SetupStatus status =
            ClaudeSessionProvider(program, {})
                .CheckSetup(cancel, SetupSurface::SettingsPage,
                            [&published](const SetupStep& step) { published.push_back(step.Name); });

        EXPECT_EQ(published, (std::vector<std::string>{"Claude Code", "Logged in"})) << program;
        ASSERT_EQ(status.Steps.size(), published.size()) << program;
    }
}

// Issue #6287: the reported program sat in the desktop app's Store folder. A program
// there gets the desktop-app hint once, whichever way its step failed.
TEST(CliSessionProviderTests, AMissingProgramUnderTheDesktopAppFolderGetsTheDesktopAppHint)
{
    const std::string missing = (TestDirectory() / "WindowsApps" / "Claude_x" / "app" / "claude.exe").string();
    const CancelToken cancel;

    const SetupStatus status = ClaudeSessionProvider(missing, {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});

    ASSERT_EQ(status.Steps.size(), 2u);
    const SetupStep& program = status.Steps[0];
    EXPECT_EQ(program.State, SetupStepState::Failed);
    EXPECT_EQ(program.Found, "Claude Code is not at " + missing + ".");
    EXPECT_EQ(program.Fix, "Click Find it or Browse to pick " + kClaudeToPick +
                               ", or install Claude Code from claude.com/claude-code. The Claude desktop app is a different "
                               "program: it cannot run the editor's AI Assistant.");
}

#if defined(_WIN32)
TEST(CliSessionProviderTests, CheckSetupRefusesACommandScriptWithoutRunningIt)
{
    const std::string script = (TestDirectory() / "claude.cmd").string();
    const CancelToken cancel;

    const SetupStatus status = ClaudeSessionProvider(script, {}).CheckSetup(cancel, SetupSurface::SettingsPage, {});

    ASSERT_EQ(status.Steps.size(), 2u);
    const SetupStep& program = status.Steps[0];
    EXPECT_EQ(program.State, SetupStepState::Failed);
    EXPECT_EQ(program.Found, script + " is a command script, which the editor does not run.");
    EXPECT_TRUE(program.FirstOutput.empty());
    EXPECT_EQ(status.Steps[1].State, SetupStepState::Waiting);
}
#endif

TEST(CliSessionProviderTests, ALoggedOutSessionRefusesTheTurnWithTheFix)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "logged-out");
    CodexSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("hello"), events, cancel);

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_TRUE(events.Result.NotReady);
    EXPECT_EQ(events.Result.Error, "Signed out. Run \"codex login\" in a terminal, then send the prompt again.");
}

// A reply whose text comes in two blocks around a tool call (issue #3435): the second block
// starts a new paragraph, as the model wrote them, instead of running on from the first's
// last word. The break travels with the second block's first delta.
TEST(CliSessionProviderTests, TextBlocksAroundAToolCallAreSeparatedByAParagraphBreak)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "replay");
    const std::string fixture = Fixture("claude-two-text-blocks.stdout");
    ScopedEnvironmentVariable replay("FAKE_AGENT_CLI_REPLAY", fixture.c_str());
    ClaudeSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("Make a lantern and save."), events, cancel);

    const std::string reply = "I'll create the lantern, then save the scene.\n\nThe create_entity call succeeded.";
    const std::vector<std::string> expected = {std::string("session:") + kFixtureSession,
                                               "delta:I'll create the lantern,",
                                               "delta: then save the scene.",
                                               "tool:mcp__gameengine__create_entity",
                                               "delta:\n\nThe create_entity call succeeded.",
                                               "finished:" + reply};
    EXPECT_EQ(events.Log, expected);
    EXPECT_EQ(events.Result.Text, reply);
}

// Codex reports each message whole; a later message (after a command it ran) starts a new
// paragraph, as with Claude's text blocks.
TEST(CliSessionProviderTests, CodexMessagesAroundACommandAreSeparatedByAParagraphBreak)
{
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "replay");
    const std::string fixture = Fixture("codex-two-messages.stdout");
    ScopedEnvironmentVariable replay("FAKE_AGENT_CLI_REPLAY", fixture.c_str());
    CodexSessionProvider provider(FakeCli(), {});
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(Request("What is in the scene?"), events, cancel);

    const std::string reply = "I will look at the scene first.\n\nIt holds seven entities.";
    const std::vector<std::string> expected = {std::string("session:") + kFixtureSession,
                                               "delta:I will look at the scene first.",
                                               "tool:command_execution",
                                               "delta:\n\nIt holds seven entities.",
                                               "finished:" + reply};
    EXPECT_EQ(events.Log, expected);
    EXPECT_EQ(events.Result.Text, reply);
}

namespace
{
// The content of the one stream-json message a Claude session's turn writes on stdin.
nlohmann::json SessionContent(const ClaudeSessionProvider& provider, const AgentTurnRequest& request)
{
    return nlohmann::json::parse(provider.TurnInput(request))["message"]["content"];
}
} // namespace

// A text block just before each image names it, so that the model can tell which file it sees.
TEST(CliSessionProviderTests, AClaudeTurnWithImagesSendsOneStreamJsonMessageOnStdin)
{
    const ClaudeSessionProvider provider("claude", {});
    const std::vector<PromptFile> images = {PromptImage("map.png", "Maps/map.png", "PNG!")};
    AgentTurnRequest request = Request("What is on this map?");
    EXPECT_EQ(provider.TurnInput(request), "What is on this map?") << "a turn without images sends its text";
    request.Images = images;

    const std::vector<std::string> arguments = provider.TurnArguments(request);
    const auto format = std::find(arguments.begin(), arguments.end(), "--input-format");
    ASSERT_NE(format, arguments.end());
    ASSERT_NE(format + 1, arguments.end());
    EXPECT_EQ(*(format + 1), "stream-json");

    const std::string input = provider.TurnInput(request);
    ASSERT_FALSE(input.empty());
    EXPECT_EQ(input.back(), '\n');
    EXPECT_EQ(input.find('\n'), input.size() - 1) << "the CLI reads one message a line";
    const nlohmann::json message = nlohmann::json::parse(input);
    EXPECT_EQ(message["type"], "user");
    const nlohmann::json& content = message["message"]["content"];
    ASSERT_EQ(content.size(), 3u);
    EXPECT_EQ(content[0]["type"], "text");
    EXPECT_EQ(content[0]["text"], "<image name=\"map.png\" path=\"Maps/map.png\" />");
    EXPECT_EQ(content[1]["type"], "image");
    EXPECT_EQ(content[1]["source"]["data"], "UE5HIQ==");
    EXPECT_EQ(content[2]["text"], "What is on this map?");
    EXPECT_TRUE(provider.Capabilities().SendsImages);
    const auto tools = std::find(arguments.begin(), arguments.end(), "--tools");
    ASSERT_NE(tools, arguments.end());
    ASSERT_NE(tools + 1, arguments.end());
    EXPECT_EQ(*(tools + 1), "") << "an image from outside the project needs no tool";
    EXPECT_EQ(std::find(arguments.begin(), arguments.end(), "--permission-mode"), arguments.end())
        << "a turn without a file tool needs no read bound";
    EXPECT_EQ(std::find(arguments.begin(), arguments.end(), "--settings"), arguments.end());
}

namespace
{
// A folder of the test's own under the system temp folder, named for the test and removed when
// the test ends, however it ends.
struct ScopedTestFolder
{
    ScopedTestFolder()
        : Path(std::filesystem::temp_directory_path() / "ai-cli-session-tests" /
               ::testing::UnitTest::GetInstance()->current_test_info()->name())
    {
        std::filesystem::remove_all(Path);
        std::filesystem::create_directories(Path);
    }
    ~ScopedTestFolder()
    {
        std::error_code ignored;
        std::filesystem::remove_all(Path, ignored);
    }
    ScopedTestFolder(const ScopedTestFolder&) = delete;
    ScopedTestFolder& operator=(const ScopedTestFolder&) = delete;

    const std::filesystem::path Path;
};

// The value that follows `flag` in `arguments`; empty when the flag is not there.
std::string FlagValue(const std::vector<std::string>& arguments, std::string_view flag)
{
    const auto found = std::find(arguments.begin(), arguments.end(), flag);
    return found == arguments.end() || found + 1 == arguments.end() ? std::string() : *(found + 1);
}
} // namespace

// An image of the project goes as its tag alone, and the session gets its Read tool and the line
// that tells the model to open the image; an image from outside the project still goes as bytes.
TEST(CliSessionProviderTests, AClaudeTurnNamesAProjectImageByItsPathAndOpensItWithRead)
{
    const ClaudeSessionProvider provider("claude", {});
    std::vector<PromptFile> images = {PromptImage("map.png", "Maps/map.png", "PNG!"),
                                      PromptImage("south.png", "south.png", "S")};
    images[0].InProject = true;
    AgentTurnRequest request = Request("Compare them.");
    request.SystemPrompt = "Be brief.";
    request.Images = images;

    const nlohmann::json content = SessionContent(provider, request);
    ASSERT_EQ(content.size(), 4u);
    EXPECT_EQ(content[0]["text"], "<image name=\"map.png\" path=\"Maps/map.png\" />");
    EXPECT_EQ(content[1]["text"], "<image name=\"south.png\" path=\"south.png\" />") << "no bytes follow map.png";
    EXPECT_EQ(content[2]["source"]["data"], "Uw==");
    EXPECT_EQ(content[3]["text"], "Compare them.");

    const std::vector<std::string> arguments = provider.TurnArguments(request);
    EXPECT_EQ(FlagValue(arguments, "--tools"), "Read");
    EXPECT_EQ(FlagValue(arguments, "--permission-prompts"), "none");
    // The read bound: every call that would prompt is denied, and the file tools refuse reads
    // outside the working folders whatever the program's own settings allow.
    EXPECT_EQ(FlagValue(arguments, "--permission-mode"), "dontAsk");
    const nlohmann::json settings = nlohmann::json::parse(FlagValue(arguments, "--settings"), nullptr, false);
    EXPECT_EQ(settings, nlohmann::json::parse(R"({"permissions":{"blockReadsOutsideWorkingDirectories":true}})"));
    EXPECT_EQ(FlagValue(arguments, "--append-system-prompt"),
              "Be brief. An <image> tag that no image follows names an image file in the project by its path: open "
              "it with the Read tool to see it before you answer.");
}

// Before the program starts, a project image's file must still hold what was added; the turn that
// it fails names the file and the fix, and the program never runs.
TEST(CliSessionProviderTests, AClaudeTurnWhoseProjectImageChangedFailsByNameBeforeTheProgramRuns)
{
    const ScopedTestFolder folder;
    const std::filesystem::path& project = folder.Path;
    std::filesystem::create_directories(project / "Maps");
    std::ofstream(project / "Maps" / "map.png", std::ios::binary) << "PNG?";
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "echo");
    ClaudeSessionProvider provider(FakeCli(), project);
    std::vector<PromptFile> images = {PromptImage("map.png", "Maps/map.png", "PNG!")};
    images[0].InProject = true;
    AgentTurnRequest request = Request("What is on this map?");
    request.Images = images;
    RecordingTurnEvents events;
    CancelToken cancel;

    provider.RunTurn(request, events, cancel);
    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Failed);
    EXPECT_EQ(events.Result.Error, "map.png changed after it was added. Remove it and add it again, so that the "
                                   "prompt sends what the file holds now.");
    EXPECT_TRUE(events.Result.Text.empty()) << "the program did not run";

    std::ofstream(project / "Maps" / "map.png", std::ios::binary) << "PNG!";
    RecordingTurnEvents sent;
    provider.RunTurn(request, sent, cancel);
    EXPECT_EQ(sent.Result.Outcome, TurnOutcome::Succeeded) << sent.Result.Error;
    EXPECT_EQ(sent.Result.Text.find("UE5HIQ"), std::string::npos) << "no image bytes on stdin: " << sent.Result.Text;
}

// Each image follows its own name, in the order of the prompt's files.
TEST(CliSessionProviderTests, AClaudeTurnWithTwoImagesNamesEachJustBeforeItInOrder)
{
    const ClaudeSessionProvider provider("claude", {});
    const std::vector<PromptFile> images = {PromptImage("north.png", "Maps/north.png", "N"),
                                            PromptImage("south.png", "south.png", "S")};
    AgentTurnRequest request = Request("Compare them.");
    request.Images = images;

    const nlohmann::json content = SessionContent(provider, request);
    ASSERT_EQ(content.size(), 5u);
    EXPECT_EQ(content[0]["text"], "<image name=\"north.png\" path=\"Maps/north.png\" />");
    EXPECT_EQ(content[1]["source"]["data"], "Tg==");
    EXPECT_EQ(content[2]["text"], "<image name=\"south.png\" path=\"south.png\" />");
    EXPECT_EQ(content[3]["source"]["data"], "Uw==");
    EXPECT_EQ(content[4]["text"], "Compare them.");
}

// A text file travels in its `<file>` block in the prompt's text; the image beside it is named
// by its own tag, so the model has both names.
TEST(CliSessionProviderTests, AClaudeTurnWithAnImageAndATextFileNamesBoth)
{
    const ClaudeSessionProvider provider("claude", {});
    PromptFile notes;
    notes.Name = "notes.md";
    notes.BlockPath = "Docs/notes.md";
    notes.Kind = PromptFileKind::Text;
    notes.Bytes = "north road";
    const std::vector<PromptFile> textFiles = {notes};
    const std::vector<PromptFile> images = {PromptImage("shot.png", "Shots/shot.png", "PNG!")};
    AgentTurnRequest request = Request("What is in both files?\n\n" + PromptFiles::Blocks(textFiles));
    request.Images = images;

    const nlohmann::json content = SessionContent(provider, request);
    ASSERT_EQ(content.size(), 3u);
    EXPECT_EQ(content[0]["text"], "<image name=\"shot.png\" path=\"Shots/shot.png\" />");
    EXPECT_EQ(content[1]["type"], "image");
    EXPECT_EQ(content[2]["text"], "What is in both files?\n\n<file name=\"notes.md\" path=\"Docs/notes.md\">\n"
                                  "north road\n</file>");
}

// Claude Code sends the stdin message to the Claude API: a message over the API's request limit
// fails before the program starts, and one at the limit goes.
TEST(CliSessionProviderTests, AClaudeTurnOverTheApisRequestLimitFailsWithTheFixBeforeTheProgramRuns)
{
    const ClaudeSessionProvider provider("claude", {});
    const AgentTurnRequest request = Request("hello");
    std::string input(kMaxClaudeRequestBytes, 'a');
    EXPECT_TRUE(provider.TurnRefusal(request, input).empty());
    input.push_back('a');
    EXPECT_EQ(provider.TurnRefusal(request, input),
              "This prompt is 128 MB once encoded; the Claude API takes at most 128 MB in one request. Remove an "
              "image, or save the images in the project, where Claude (Subscription) opens them itself, then send "
              "it again.");
}

TEST(CliSessionProviderTests, ACodexSessionDoesNotSendImages)
{
    const CodexSessionProvider provider("codex", "C:/Project");
    EXPECT_FALSE(provider.Capabilities().SendsImages);
    EXPECT_FALSE(provider.Capabilities().OpensProjectImages);
}
} // namespace GameEngine
