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

/// The chosen connection's setup as the AI Assistant panel shows it. Its look at open starts no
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

    /// `searchRoots` gives the PATH folders a bare program name is looked up in.
    AgentSetupWatch(JobSystem::WorkStealingThreadPool& jobs, CliSessionProvider::SearchRoots searchRoots);
    /// Cancels a look or a check in flight without a wait: the job ends at its cancel token.
    ~AgentSetupWatch();

    AgentSetupWatch(const AgentSetupWatch&) = delete;
    AgentSetupWatch& operator=(const AgentSetupWatch&) = delete;

    /// Follows the connection `providerId`: looks again when it or its setup changed, and takes
    /// the result of a job that ended. Call it on each refresh of the panel; true when
    /// GetState() or Problem() changed.
    bool Update(const std::string& providerId);
    /// Runs the whole check of the connection that Update() follows: its programs, or the key's request.
    void CheckNow();

    State GetState() const { return m_State; }
    /// While NotReady: the first failed step's finding and its fix, as the panel words them.
    const std::string& Problem() const { return m_Problem; }
    /// While NotReady: the failed step is the login, which the user fixes outside the editor, then Check.
    bool LoginProblem() const { return m_LoginProblem; }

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
    bool m_LoginProblem = false;
};
} // namespace GameEngine
