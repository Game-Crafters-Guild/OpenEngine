#include "AgentConversationController.h"

#include "AgentSessionState.h"
#include "AiAssistantSettings.h"
#include "AssistantAttachment.h"
#include "AssistantGate.h"
#include "PromptFiles/PromptFiles.h"
#include "SetupJobs.h"
#include "Providers/CancelToken.h"
#include "Providers/CliSessionProvider.h"
#include "Providers/IAgentProvider.h"

#include "Editor/EditorPaths.h"
#include "Editor/Registries/DebugRequestGateRegistry.h"
#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{
constexpr const char* kSystemPrompt =
    "You are the AI Assistant inside a game engine's editor. Answer concisely and practically.";

// The system prompt's line for a turn that has the editor's tools, naming the mode and
// what it lets run, so the model plans for it.
std::string ModeLine(AssistantMode mode)
{
    std::string line = " You can act in the editor through the editor_assistant tools. The conversation's mode "
                       "is " +
                       std::string(DescribeAssistantMode(mode).Label) + ": ";
    switch (mode)
    {
    case AssistantMode::ReadOnly:
        line += "only reads run (state, hierarchy, components, logs, screenshots, the render graph); anything "
                "that changes the scene, the view or the project is refused.";
        break;
    case AssistantMode::Auto:
        line += "reads, view changes, scene edits the user can undo and injected input run; actions that cannot "
                "be undone (saving, project files, play mode, project settings, builds, captures) wait for the "
                "user to allow them.";
        break;
    case AssistantMode::AskBeforeEveryEdit:
        line += "reads and view changes run; every scene edit, injected input and action that cannot be undone "
                "waits for the user to allow it.";
        break;
    case AssistantMode::EditFreely:
        line += "every tool you are given runs, including saving, project files, play mode and project "
                "settings, which cannot be undone as one step.";
        break;
    }
    return line + " A refused call says why; tell the user what to change instead of retrying it.";
}

// The editor's project root, where each local session's records are kept.
std::filesystem::path ProjectRoot()
{
    return Editor::GetCurrentEditorProjectPaths().projectRoot;
}
// Forwards a turn's events from the turn's job into the mailbox. A local session's id
// is recorded at once, so the next turn continues the session even when this one fails
// or is stopped later.
class MailboxTurnEvents final : public AgentTurnEvents
{
public:
    MailboxTurnEvents(TurnMailbox& mailbox, Conversation::TurnId turn, const IAgentProvider& provider)
        : m_Mailbox(mailbox)
        , m_Turn(turn)
        , m_Provider(provider)
    {
    }

    void OnTextDelta(std::string_view text) override
    {
        m_Text.append(text);
        m_Mailbox.PostText(m_Turn, text);
    }
    void OnToolActivity(const ToolActivity& activity) override { m_Mailbox.PostToolActivity(m_Turn, activity); }
    void OnToolFailed(const ToolFailure& failure) override { m_Mailbox.PostToolFailed(m_Turn, failure); }
    void OnSessionId(std::string_view sessionId) override
    {
        AgentSessionState::Get().SetSessionId(m_Provider, std::string(sessionId));
    }
    void OnFinished(const TurnResult& result) override
    {
        m_Finished = true;
        m_Mailbox.PostFinished(m_Turn, result);
    }

    // Ends a turn whose provider threw before reporting how it ended. The reply keeps
    // the text that streamed before the failure, as a provider's own failure would.
    void FailUnfinished(std::string_view what)
    {
        if (m_Finished)
            return;
        TurnResult result;
        result.Outcome = TurnOutcome::Failed;
        result.Text = std::move(m_Text);
        result.Error = "The provider stopped with an unexpected error: " + std::string(what) +
                       ". Send the message again; if it repeats, the editor log has the details.";
        OnFinished(result);
    }

private:
    TurnMailbox& m_Mailbox;
    Conversation::TurnId m_Turn;
    const IAgentProvider& m_Provider;
    std::string m_Text;
    bool m_Finished = false;
};

// Runs one turn in its job; whatever the provider throws ends the turn instead.
void RunProviderTurn(IAgentProvider& provider, const AgentTurnRequest& request, MailboxTurnEvents& events,
                     const CancelToken& cancel)
{
    try
    {
        provider.RunTurn(request, events, cancel);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("AI Assistant: provider '{}' threw during a turn: {}", provider.Id(), e.what());
        events.FailUnfinished(e.what());
    }
    catch (...)
    {
        Logger::Log::Error("AI Assistant: provider '{}' threw a non-standard exception during a turn",
                           provider.Id());
        events.FailUnfinished("an unknown exception");
    }
}

// Reads `provider`'s sessions in a job of the setup channel and posts them; a read that throws posts
// an empty list, so the controller never waits for a list.
void ReadSessions(std::shared_ptr<CliSessionProvider> provider, std::shared_ptr<CancelToken> cancel,
                  std::shared_ptr<TurnMailbox> mailbox)
{
    SessionListUpdate update;
    update.ProviderId = std::string(provider->Id());
    try
    {
        update.List = provider->ListSessions(*cancel);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("AI Assistant: reading the sessions of '{}' threw: {}", provider->Id(), e.what());
    }
    catch (...)
    {
        Logger::Log::Error("AI Assistant: reading the sessions of '{}' threw a non-standard exception",
                           provider->Id());
    }
    mailbox->PostSessionList(std::move(update));
}
} // namespace

// Written by the tools check job, read by TakeActingCheck() on the UI thread.
struct AgentConversationController::ActingCheck
{
    CancelToken Cancel;
    std::mutex Mutex;
    bool Done = false;
    std::string Refusal;
};

// Shared by the UI thread (which cancels it) and the turn's job (which runs it).
// Owns the history the request's span points into.
struct AgentConversationController::TurnInFlight
{
    Conversation::TurnId Turn = 0;
    std::shared_ptr<IAgentProvider> Provider;
    std::vector<ConversationMessage> History;
    /// The images of the user's message, which the request's span points into.
    std::vector<PromptFile> Images;
    AgentTurnRequest Request;
    CancelToken Cancel;
    /// The editor's MCP server the request attaches, when it does.
    std::optional<AgentToolAttachment> Tools;
    /// The turn's job; written and read on the UI thread only.
    JobSystem::TaskHandle Job;
};

AgentConversationController::AgentConversationController(ProviderLookup lookup,
                                                         JobSystem::WorkStealingThreadPool& jobs)
    : m_Lookup(std::move(lookup))
    , m_JobSystem(jobs)
    , m_Mode(AiAssistantSettings::LastMode())
{
}

AgentConversationController::~AgentConversationController()
{
    // No wait: the jobs hold what they touch and end on their own.
    if (m_InFlight)
        m_InFlight->Cancel.Cancel();
    EndWaitingTurn();
    if (m_SessionReadCancel)
        m_SessionReadCancel->Cancel();
    if (m_ActingCheck)
        m_ActingCheck->Cancel.Cancel();
    CloseActing();
}

void AgentConversationController::SetProvider(std::string providerId)
{
    if (providerId == m_ProviderId)
        return;
    if (!m_Conversation.Messages().empty() || m_ContinuedSession)
        NewConversation();
    m_ProviderId = std::move(providerId);
    m_SessionList.reset();
    // The provider's own session, if it continues one, keeps the mode it ran in.
    m_Mode = ModeOfSession(AgentSessionState::Get().SessionId(m_ProviderId));
    FollowActing();
}

void AgentConversationController::SetMode(AssistantMode mode)
{
    m_Mode = mode;
    AiAssistantSettings::SetLastMode(mode);
    if (m_GateSession != 0)
        AssistantGate::Get().SetMode(m_GateSession, mode);
    AgentSessionState::Get().SetSessionMode(m_ProviderId, mode);
}

void AgentConversationController::Answer(uint64_t requestId, AssistantAnswer answer)
{
    if (m_GateSession != 0)
        AssistantGate::Get().Answer(m_GateSession, requestId, answer);
}

std::span<const AssistantAction> AgentConversationController::Actions() const
{
    const AssistantActionLedger* ledger = m_GateSession != 0 ? AssistantGate::Get().Ledger(m_GateSession) : nullptr;
    return ledger ? ledger->Actions() : std::span<const AssistantAction>();
}

const AssistantUndoSnapshot& AgentConversationController::UndoHistory() const
{
    return AssistantGate::Get().UndoHistory();
}

void AgentConversationController::UndoTurn(Conversation::TurnId turn)
{
    if (m_GateSession != 0)
        AssistantGate::Get().RequestUndoTurn(m_GateSession, turn);
}

AgentActionsRevision AgentConversationController::ActionsRevision() const
{
    const AssistantGate& gate = AssistantGate::Get();
    const AssistantActionLedger* ledger = m_GateSession != 0 ? gate.Ledger(m_GateSession) : nullptr;
    return {ledger ? ledger->Revision() : 0, gate.UndoHistoryRevision()};
}

AgentActionsRevision AgentConversationController::TurnRevision(Conversation::TurnId turn) const
{
    AgentActionsRevision revision;
    bool steps = false;
    for (const AssistantAction& action : Actions())
    {
        if (action.Turn != turn)
            continue;
        revision.Ledger = std::max(revision.Ledger, action.Revision);
        steps = steps || action.UndoEntryId != 0;
    }
    if (steps)
        revision.Undo = AssistantGate::Get().UndoHistoryRevision();
    return revision;
}

AssistantMode AgentConversationController::ModeOfSession(std::string_view sessionId) const
{
    return AgentSessionState::Get().SessionMode(m_ProviderId, sessionId).value_or(AiAssistantSettings::LastMode());
}

// Drops the last tools answer and cancels a check in flight; starts nothing.
void AgentConversationController::FollowActing()
{
    if (m_ActingCheck)
        m_ActingCheck->Cancel.Cancel();
    m_ActingCheck.reset();
    m_ActingAnswered = false;
    m_ActingGeneration = AiAssistantSettings::SetupGeneration();
    m_ActingRefusal = AssistantAttachment::Unavailable();
}

void AgentConversationController::CheckActing()
{
    FollowActing();
    std::shared_ptr<CliSessionProvider> provider =
        m_ActingRefusal.empty() ? std::dynamic_pointer_cast<CliSessionProvider>(m_Lookup(m_ProviderId)) : nullptr;
    if (!provider)
    {
        m_ActingAnswered = true;
        return;
    }
    if (!m_Jobs)
        m_Jobs = SetupJobs::Channel(m_JobSystem);
    auto check = std::make_shared<ActingCheck>();
    // The job holds the check and the provider, never this controller.
    const JobSystem::TaskHandle job =
        m_Jobs->Submit([check, provider = std::move(provider), node = AiAssistantSettings::NodeExecutable(),
                        port = Editor::EditorDebugPort()] { RunActingCheck(*check, *provider, node, port); });
    // A pool that shuts down runs no job: nothing would answer.
    if (!job.IsValid())
    {
        m_ActingAnswered = true;
        return;
    }
    m_ActingCheck = std::move(check);
}

// Runs on a job of the setup channel. A check that throws refuses, so the panel never waits on it.
void AgentConversationController::RunActingCheck(ActingCheck& check, CliSessionProvider& provider,
                                                 const std::string& node, uint16_t port)
{
    std::string refusal;
    try
    {
        refusal = AssistantAttachment::ActingRefusal(provider, node, port, SetupSurface::Panel, check.Cancel);
    }
    catch (const std::exception& e)
    {
        refusal = std::string("Checking the editor's tools failed: ") + e.what();
    }
    catch (...)
    {
        refusal = "Checking the editor's tools failed with an unknown error.";
    }
    std::lock_guard lock(check.Mutex);
    check.Refusal = std::move(refusal);
    check.Done = true;
}

void AgentConversationController::TakeActingCheck()
{
    if (!m_ActingCheck)
        return;
    {
        std::lock_guard lock(m_ActingCheck->Mutex);
        if (!m_ActingCheck->Done)
            return;
        m_ActingRefusal = std::move(m_ActingCheck->Refusal);
    }
    m_ActingCheck.reset();
    m_ActingAnswered = true;
}

bool AgentConversationController::WaitsForActing() const
{
    if (m_ActingAnswered || !m_ActingRefusal.empty())
        return false;
    const std::shared_ptr<IAgentProvider> provider = m_Lookup(m_ProviderId);
    return provider && provider->Capabilities().CanActWithTools;
}

void AgentConversationController::CloseActing()
{
    if (m_GateSession == 0)
        return;
    AssistantGate::Get().Close(m_GateSession);
    AssistantAttachment::Remove(m_GateSession);
    m_GateSession = 0;
}

void AgentConversationController::AttachTools(TurnInFlight& turn)
{
    if (!turn.Provider->Capabilities().CanActWithTools || !m_ActingRefusal.empty())
        return;
    AssistantGate& gate = AssistantGate::Get();
    if (m_GateSession == 0)
        m_GateSession = gate.Open(m_Mode, ProjectRoot());
    turn.Tools = AssistantAttachment::Write(AiAssistantSettings::NodeExecutable(), Editor::EditorDebugPort(),
                                            gate.Token(m_GateSession), ProjectRoot(), m_GateSession);
    if (!turn.Tools)
    {
        Logger::Log::Warning("AI Assistant: the MCP configuration for this turn could not be written; the turn "
                             "runs without the editor's tools");
        return;
    }
    turn.Request.Tools = &*turn.Tools;
    turn.Request.SystemPrompt += ModeLine(m_Mode);
    gate.StartTurn(m_GateSession, turn.Turn);
}

bool AgentConversationController::Send(std::string text, SentMarkups markups, std::vector<PromptFile> files,
                                       std::string model, std::string effort)
{
    if (text.size() > Conversation::kMaxMessageBytes)
        return false;
    const Conversation::TurnId turn =
        m_Conversation.AddTurn(std::move(text), std::move(markups), std::move(files), m_ProviderId,
                               std::move(model), std::move(effort), std::chrono::system_clock::now());
    m_Queue.push_back(turn);
    return true;
}

void AgentConversationController::Retry(size_t messageIndex)
{
    const auto messages = m_Conversation.Messages();
    if (messageIndex == 0 || messageIndex >= messages.size())
        return;
    const ConversationMessage& reply = messages[messageIndex];
    if (reply.Role != MessageRole::Assistant || reply.Status != MessageStatus::Failed || reply.Retried ||
        reply.ProviderId != m_ProviderId)
        return;
    // AddTurn takes copies, made before it grows the messages these refer to.
    const Conversation::TurnId turn = m_Conversation.AddTurn(messages[messageIndex - 1].Text,
                                                             messages[messageIndex - 1].Markups,
                                                             messages[messageIndex - 1].Files, m_ProviderId,
                                                             reply.Model, reply.Effort,
                                                             std::chrono::system_clock::now());
    m_Queue.push_back(turn);
    m_Conversation.MarkRetried(m_Conversation.TurnOf(messageIndex));
}

void AgentConversationController::Stop()
{
    for (const Conversation::TurnId turn : m_Queue)
        m_Conversation.CancelQueued(turn);
    m_Queue.clear();
    if (!m_InFlight)
        return;
    m_InFlight->Cancel.Cancel();
    EndWaitingTurn();
    // The turn's calls waiting on their rows are cancelled now, not when its CLI exits.
    if (m_InFlight->Tools && m_GateSession != 0)
        AssistantGate::Get().EndTurn(m_GateSession);
}

void AgentConversationController::NewConversation()
{
    Stop();
    CloseActing();
    m_Conversation.Clear();
    m_ContinuedSession.reset();
    m_SessionLost = false;
    m_Mode = AiAssistantSettings::LastMode();
}

void AgentConversationController::ContinueSession(CliSessionSummary session)
{
    NewConversation();
    m_Mode = ModeOfSession(session.Id);
    AgentSessionState::Get().ResumeSession(m_ProviderId, session.Id);
    m_ContinuedSession = std::move(session);
}

void AgentConversationController::RequestSessionList()
{
    m_SessionList.reset();
    if (m_SessionReadRunning)
    {
        m_SessionReadAgain = true;
        return;
    }
    StartSessionRead();
}

void AgentConversationController::StartSessionRead()
{
    // The same lookup turns use; only a local session keeps a session list.
    std::shared_ptr<CliSessionProvider> provider = std::dynamic_pointer_cast<CliSessionProvider>(m_Lookup(m_ProviderId));
    if (!provider)
    {
        m_SessionList = CliSessionList{};
        return;
    }
    m_SessionReadCancel = std::make_shared<CancelToken>();
    m_SessionReadRunning = true;
    m_SessionReadAgain = false;
    if (!m_Jobs)
        m_Jobs = SetupJobs::Channel(m_JobSystem);
    const std::string providerId(provider->Id());
    // The job holds the provider, the token and the mailbox, never this controller.
    const JobSystem::TaskHandle job =
        m_Jobs->Submit([provider = std::move(provider), cancel = m_SessionReadCancel, mailbox = m_Mailbox]
                       { ReadSessions(provider, cancel, mailbox); });
    // A pool that shuts down runs no job: an empty list ends the read.
    if (!job.IsValid())
        m_Mailbox->PostSessionList({.ProviderId = providerId});
}

void AgentConversationController::TakeSessionList()
{
    std::optional<SessionListUpdate> update = m_Mailbox->TakeSessionList();
    if (!update)
        return;
    m_SessionReadRunning = false;
    // A list read for a connection the user has since left is dropped.
    if (update->ProviderId == m_ProviderId)
        m_SessionList = std::move(update->List);
    if (m_SessionReadAgain)
        StartSessionRead();
}

void AgentConversationController::ForgetLostSession(const IAgentProvider& provider)
{
    AgentSessionState::Get().SetSessionId(provider, {});
    m_ContinuedSession.reset();
    m_SessionLost = true;
}

bool AgentConversationController::Update()
{
    const uint64_t revision = m_Conversation.Revision();
    for (TurnUpdate& update : m_Mailbox->Take())
    {
        m_Conversation.AppendReply(update.Turn, update.Text, update.ToolActivities, update.FailedToolCalls);
        if (!update.Result)
            continue;
        m_Conversation.Finish(update.Turn, *update.Result);
        if (update.Result->Outcome == TurnOutcome::Succeeded && !update.Result->Model.empty())
            if (const ConversationMessage* reply = m_Conversation.Reply(update.Turn); reply && !reply->Model.empty())
                AiAssistantSettings::SetAnsweredModel(reply->ProviderId, reply->Model, update.Result->Model);
        if (!m_InFlight || m_InFlight->Turn != update.Turn)
            continue;
        if (m_InFlight->Tools && m_GateSession != 0)
            AssistantGate::Get().EndTurn(m_GateSession);
        // The session the turn reported (if any) ran in the mode chosen now, a change
        // made while the turn ran included.
        AgentSessionState::Get().SetSessionMode(m_InFlight->Provider->Id(), m_Mode);
        if (update.Result->Outcome == TurnOutcome::Failed && update.Result->SessionNotFound &&
            !m_InFlight->Request.SessionId.empty())
            ForgetLostSession(*m_InFlight->Provider);
        m_InFlight.reset();
    }
    TakeSessionList();
    // A changed executable or provider makes the last tools answer stale.
    if (AiAssistantSettings::SetupGeneration() != m_ActingGeneration)
        FollowActing();
    TakeActingCheck();
    while (!m_InFlight && !m_Queue.empty())
    {
        // The turn runs with the editor's tools, or says why not, only once the check answered.
        if (WaitsForActing())
        {
            if (!m_ActingCheck)
                CheckActing();
            if (m_ActingCheck)
                break;
            continue;
        }
        StartNextTurn();
    }
    return m_Conversation.Revision() != revision;
}

void AgentConversationController::StartNextTurn()
{
    const Conversation::TurnId turn = m_Queue.front();
    m_Queue.pop_front();
    const ConversationMessage* user = m_Conversation.UserMessage(turn);
    const ConversationMessage* reply = m_Conversation.Reply(turn);
    if (!user || !reply)
        return;

    auto inFlight = std::make_shared<TurnInFlight>();
    inFlight->Turn = turn;
    inFlight->Provider = m_Lookup(reply->ProviderId);
    if (!inFlight->Provider)
    {
        TurnResult refused;
        refused.Error = "Unknown provider '" + reply->ProviderId + "': choose one in the provider menu.";
        m_Conversation.Finish(turn, refused);
        return;
    }
    const ProviderCapabilities capabilities = inFlight->Provider->Capabilities();
    std::string refusal = PromptFiles::SendRefusal(user->Files, capabilities);
    if (refusal.empty())
        refusal = PromptFiles::FoldersSendRefusal(PromptFiles::Count(user->Files, PromptFileKind::Folder),
                                                  capabilities.ReadsProjectFiles);
    if (!refusal.empty())
    {
        TurnResult refused;
        refused.Error = std::move(refusal);
        m_Conversation.Finish(turn, refused);
        return;
    }

    // A message API resends the history; a local session continues its own transcript.
    inFlight->History = m_Conversation.HistoryBefore(turn);
    inFlight->Request.SystemPrompt = kSystemPrompt;
    inFlight->Request.History = inFlight->History;
    inFlight->Request.UserText = user->SentText();
    for (const PromptFile& file : user->Files)
        if (file.Kind == PromptFileKind::Image)
            inFlight->Images.push_back(file);
    inFlight->Request.Images = inFlight->Images;
    inFlight->Request.Model = reply->Model;
    inFlight->Request.Effort = reply->Effort;
    if (inFlight->Provider->Capabilities().OwnsTranscript)
        inFlight->Request.SessionId = AgentSessionState::Get().SessionId(reply->ProviderId);
    AttachTools(*inFlight);

    m_Conversation.Start(turn);
    m_SessionLost = false;
    // The shared_ptr keeps the provider alive for the whole turn, so a provider the
    // settings replace mid-turn cannot record its session into the new connection
    // (AgentSessionState::SetSessionId matches by instance).
    m_InFlight = inFlight;
    if (!m_TurnJobs)
        m_TurnJobs = SetupJobs::TurnChannel(m_JobSystem);
    // The job holds the turn and the mailbox, never this controller.
    inFlight->Job = m_TurnJobs->Submit([inFlight, mailbox = m_Mailbox] { RunTurnJob(*inFlight, *mailbox); });
    // A pool that shuts down runs no job: the turn ends Failed, so the queue never waits for it.
    if (!inFlight->Job.IsValid())
    {
        TurnResult result;
        result.Outcome = TurnOutcome::Failed;
        result.Error = "The editor is shutting down, so the prompt was not sent.";
        m_Mailbox->PostFinished(turn, std::move(result));
    }
}

// A turn that still waits for a slot of the turn channel never starts: it ends Stopped at once.
void AgentConversationController::EndWaitingTurn()
{
    if (!m_InFlight || !m_InFlight->Job.Cancel())
        return;
    TurnResult stopped;
    stopped.Outcome = TurnOutcome::Stopped;
    m_Mailbox->PostFinished(m_InFlight->Turn, std::move(stopped));
}

void AgentConversationController::RunTurnJob(TurnInFlight& turn, TurnMailbox& mailbox)
{
    MailboxTurnEvents events(mailbox, turn.Turn, *turn.Provider);
    // A turn stopped while it waited for its slot starts no program and sends no request.
    if (turn.Cancel.IsCancelled())
    {
        TurnResult stopped;
        stopped.Outcome = TurnOutcome::Stopped;
        events.OnFinished(stopped);
        return;
    }
    RunProviderTurn(*turn.Provider, turn.Request, events, turn.Cancel);
}
} // namespace GameEngine
