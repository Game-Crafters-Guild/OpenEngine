#pragma once

#include "Providers/CliSessionProvider.h"

#include <cstdint>
#include <memory>
#include <string>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine
{
class IAgentProvider;
struct SetupStatus;

/// A provider's setup as the AI Assistant panel shows it. Its look at open starts no
/// program and sends no request: it only looks for the program or the key. CheckNow() runs the
/// whole check; both run as jobs of the package's setup channel, never on the UI thread.
class AgentSetupWatch
{
public:
    enum class State : uint8_t
    {
        /// A look or a check runs.
        Checking,
        /// Nothing is found wrong, and no check has run: the first prompt runs it.
        NotChecked,
        Ready,
        /// Ready with a warning: the assistant answers as a conversation only.
        ReadyLimited,
        NotReady,
    };

    /// While NotReady: what the failed step is, read from the step, so the panel can name it in a word.
    enum class ProblemKind : uint8_t
    {
        None,
        /// The program is not found, or it did not start.
        ProgramMissing,
        /// The login step found no login: the user signs in outside the editor, then checks again.
        SignedOut,
        /// No API key is saved or set.
        KeyMissing,
        /// Any other failed step: an old version, another program, a refused key, a check that threw.
        Other,
    };

    /// `searchRoots` gives the PATH folders a bare program name is looked up in.
    AgentSetupWatch(JobSystem::WorkStealingThreadPool& jobs, CliSessionProvider::SearchRoots searchRoots);
    /// Cancels a look or a check in flight without a wait: the job ends at its cancel token.
    ~AgentSetupWatch();

    AgentSetupWatch(const AgentSetupWatch&) = delete;
    AgentSetupWatch& operator=(const AgentSetupWatch&) = delete;

    /// Follows `providerId`: looks again when it or its setup changed, and takes a job's result. Ready
    /// and Ready, limited hold only while IAgentProvider::SetupChecked() is true, which a passed turn
    /// also sets. True when GetState(), Problem(), GetProblemKind() or CheckSetupLeads() changed.
    bool Update(const std::string& providerId);
    /// Runs the whole check of the provider that Update() follows: its programs, or the key's
    /// request. The setup generation at the call is taken as seen, so a Check that moved it first
    /// (AiAssistantSettings::CheckSetupAgain) is not replaced by a look.
    void CheckNow();

    State GetState() const { return m_State; }
    /// While NotReady: the first failed step's finding and its fix, as the panel words them.
    const std::string& Problem() const { return m_Problem; }
    /// While NotReady: what failed; None in every other state.
    ProblemKind GetProblemKind() const { return m_ProblemKind; }
    /// While NotReady: the login step failed and its fix runs in a terminal, so Check setup is the next
    /// step and the panel's notice leads with it. False in every other state.
    bool CheckSetupLeads() const { return m_CheckSetupLeads; }

private:
    struct PendingCheck;

    /// Starts a job for the connection that Update() follows: the look, or the whole check.
    void Start(bool wholeCheck);
    static void RunLook(const std::shared_ptr<PendingCheck>& pending, const std::shared_ptr<IAgentProvider>& provider,
                        const CliSessionProvider::SearchRoots& roots);
    static void RunCheck(const std::shared_ptr<PendingCheck>& pending,
                         const std::shared_ptr<IAgentProvider>& provider);
    void TakeResult();
    void Show(const SetupStatus& status);
    void Cancel();

    JobSystem::WorkStealingThreadPool& m_JobSystem;
    CliSessionProvider::SearchRoots m_SearchRoots;
    /// The package's setup channel (SetupJobs), held from the first job.
    std::shared_ptr<JobSystem::JobChannel> m_Jobs;
    std::shared_ptr<PendingCheck> m_Pending;
    std::string m_ProviderId;
    uint64_t m_SeenGeneration = 0;
    bool m_Started = false;
    State m_State = State::Checking;
    std::string m_Problem;
    ProblemKind m_ProblemKind = ProblemKind::None;
    bool m_CheckSetupLeads = false;
};
} // namespace GameEngine
