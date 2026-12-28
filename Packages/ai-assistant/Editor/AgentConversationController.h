#pragma once

#include "AssistantActionLedger.h"
#include "AssistantMode.h"
#include "AssistantTurnUndo.h"
#include "Conversation.h"
#include "TurnMailbox.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine
{
class CancelToken;
class CliSessionProvider;
class IAgentProvider;

/// What a view of the conversation's calls last showed: the ledger's revision and the
/// undo history's (AssistantGate::UndoHistoryRevision), compared as a pair.
struct AgentActionsRevision
{
    uint64_t Ledger = 0;
    uint64_t Undo = 0;

    bool operator==(const AgentActionsRevision&) const = default;
};

/// Runs one panel's conversation: queued turns run one at a time, each as a job of the package's turn
/// channel, and report through a TurnMailbox that Update() drains. The tools check and the session read
/// are jobs of its setup channel. UI thread only.
class AgentConversationController
{
public:
    /// Returns the provider for a connection id when a turn starts; nullptr for an
    /// unknown id.
    using ProviderLookup = std::function<std::shared_ptr<IAgentProvider>(std::string_view providerId)>;

    /// `jobs` runs the tools check on the package's setup channel.
    AgentConversationController(ProviderLookup lookup, JobSystem::WorkStealingThreadPool& jobs);
    /// Cancels the running turn and every check or read, and never waits for their jobs: a package
    /// reload runs it inside DllMain, where no thread can exit (the loader lock).
    ~AgentConversationController();

    AgentConversationController(const AgentConversationController&) = delete;
    AgentConversationController& operator=(const AgentConversationController&) = delete;

    /// The provider the conversation talks to. Another id while the conversation holds messages starts
    /// a new conversation (NewConversation()). Starts no program: the last tools answer is dropped,
    /// and ActingRefusal() reads only AssistantAttachment::Unavailable().
    void SetProvider(std::string providerId);
    /// Queues the user's message with its `markups` and `files` for the current connection; it runs once the
    /// turns before it end, with `model` and `effort` (empty: the provider's default). False, and nothing
    /// queued, when `text` is longer than Conversation::kMaxMessageBytes: a prompt is refused whole, never cut.
    bool Send(std::string text, SentMarkups markups, std::vector<PromptFile> files, std::string model,
              std::string effort);
    /// Sends the prompt of the failed reply at `messageIndex` again as a new turn,
    /// answered by the same connection (and so the same local session), model and effort.
    /// The failed reply stays, marked Retried, and is retried once: does nothing for
    /// a retried reply or any other message.
    void Retry(size_t messageIndex);
    /// Ends the running turn (its reply ends Stopped with the text so far) and every
    /// queued turn.
    void Stop();
    /// Stop(), then drops every message; the conversation no longer continues a
    /// chosen session.
    void NewConversation();
    /// NewConversation(), continuing `session`, a session of the current local
    /// connection the user chose: the next turn resumes `session.Id`
    /// (AgentSessionState::ResumeSession, which also stores it for the project). The
    /// CLI's own transcript is not replayed; ContinuedSession() describes it.
    void ContinueSession(CliSessionSummary session);
    /// The session this conversation continues; nullopt for a new conversation, and
    /// once the session could not be continued.
    const std::optional<CliSessionSummary>& ContinuedSession() const { return m_ContinuedSession; }
    /// The last finished turn failed because its session could not be continued: it
    /// carried a session id and the provider said the CLI does not know it
    /// (TurnResult::SessionNotFound). That session was forgotten, in memory and for
    /// the project, so a Retry starts a new one; any other failure keeps it. Cleared
    /// when the next turn starts.
    bool SessionWasLost() const { return m_SessionLost; }

    /// Reads the current provider's sessions as a job of the package's setup channel; Update() takes
    /// the list from the mailbox into SessionList(). A provider without sessions gets an empty list at
    /// once, and a request while a read runs reads again once it ends.
    void RequestSessionList();
    /// The current connection's sessions as last read; nullopt from a request until
    /// its read ends.
    const std::optional<CliSessionList>& SessionList() const { return m_SessionList; }

    /// Once per frame: applies the turn's reports and a session list that arrived, and starts the
    /// next queued turn. A turn of a provider that can act waits, Queued, for the tools answer of the
    /// current setup. True when the conversation changed.
    bool Update();
    /// Runs the current provider's tools check (Node.js, the CLI's own condition) now, in place
    /// of any check that runs; ActingCheckRunning() until it answers. Answers at once, with no
    /// job, for a provider that cannot act or tools that are not available.
    void CheckActing();

    /// What the assistant may do in the editor, from the conversation's next request
    /// (a running turn's included). Stores it as the last-used mode, which a new
    /// conversation starts in, and as the mode of the session the conversation runs.
    void SetMode(AssistantMode mode);
    AssistantMode Mode() const { return m_Mode; }
    /// The user's answer to the conversation's waiting call `requestId`
    /// (AssistantGate::Answer).
    void Answer(uint64_t requestId, AssistantAnswer answer);
    /// Every call the conversation's assistant made to the editor, in arrival order
    /// (AssistantGate's ledger); empty before the first attached turn.
    std::span<const AssistantAction> Actions() const;
    /// The editor's undo history as the gate last read it.
    const AssistantUndoSnapshot& UndoHistory() const;
    /// Undo this turn: takes back the undo steps `turn` made, at the editor's next
    /// update, when they are then still the top of the undo stack (AssistantTurnUndo).
    void UndoTurn(Conversation::TurnId turn);
    /// Moves whenever Actions() or UndoHistory() changes.
    AgentActionsRevision ActionsRevision() const;
    /// The revision of what turn `turn`'s rows show: its records' latest change, and the
    /// undo history's when the turn made undo steps (0 otherwise).
    AgentActionsRevision TurnRevision(Conversation::TurnId turn) const;

    /// Empty when the current provider's turns can act in the editor, or no check has
    /// answered yet; otherwise why not, with the fix. A provider that cannot call tools at
    /// all answers empty: ask its capabilities first.
    const std::string& ActingRefusal() const { return m_ActingRefusal; }
    /// The current provider's check of its tools is still running; ActingRefusal() has no
    /// answer from it yet.
    bool ActingCheckRunning() const { return m_ActingCheck != nullptr; }

    const Conversation& GetConversation() const { return m_Conversation; }
    /// A turn is running or queued.
    bool IsBusy() const { return m_InFlight != nullptr || !m_Queue.empty(); }

private:
    struct TurnInFlight;
    struct ActingCheck;

    /// One turn's job: runs `turn` and reports into `mailbox`.
    static void RunTurnJob(TurnInFlight& turn, TurnMailbox& mailbox);
    /// Cancels the job of a turn that waits for a slot, and ends that turn Stopped.
    void EndWaitingTurn();
    void StartNextTurn();
    void TakeSessionList();
    void StartSessionRead();
    void ForgetLostSession(const IAgentProvider& provider);
    void FollowActing();
    static void RunActingCheck(ActingCheck& check, CliSessionProvider& provider, const std::string& node,
                               uint16_t port);
    void TakeActingCheck();
    /// The next turn waits for the tools answer: the provider can act, the tools are
    /// available, and no check answered for the current setup.
    bool WaitsForActing() const;
    void CloseActing();
    void AttachTools(TurnInFlight& turn);
    AssistantMode ModeOfSession(std::string_view sessionId) const;

    ProviderLookup m_Lookup;
    JobSystem::WorkStealingThreadPool& m_JobSystem;
    /// The package's setup channel (SetupJobs), held from the first tools check or session read.
    std::shared_ptr<JobSystem::JobChannel> m_Jobs;
    /// The package's turn channel (SetupJobs::TurnChannel), held from the first turn.
    std::shared_ptr<JobSystem::JobChannel> m_TurnJobs;
    std::string m_ProviderId;
    Conversation m_Conversation;
    std::deque<Conversation::TurnId> m_Queue;
    /// The turn handed to its job, until Update() applies its result.
    std::shared_ptr<TurnInFlight> m_InFlight;
    /// Shared with the turn's job and the session read, alive as long as any of them is.
    std::shared_ptr<TurnMailbox> m_Mailbox = std::make_shared<TurnMailbox>();

    std::optional<CliSessionSummary> m_ContinuedSession;
    bool m_SessionLost = false;

    AssistantMode m_Mode;
    /// The AssistantGate session of this conversation's attached turns; 0 before the
    /// first one and after the conversation ends.
    uint64_t m_GateSession = 0;
    std::string m_ActingRefusal;
    /// AiAssistantSettings::SetupGeneration() that m_ActingRefusal answers; Update() drops the
    /// answer when it moves.
    uint64_t m_ActingGeneration = 0;
    /// A tools check answered for m_ActingGeneration.
    bool m_ActingAnswered = false;
    /// The running tools check, shared with its job; dropping it never waits for the job.
    std::shared_ptr<ActingCheck> m_ActingCheck;

    std::optional<CliSessionList> m_SessionList;
    /// The running session read's token; the destructor cancels it and never waits for the job.
    std::shared_ptr<CancelToken> m_SessionReadCancel;
    bool m_SessionReadRunning = false;
    bool m_SessionReadAgain = false;
};
} // namespace GameEngine
