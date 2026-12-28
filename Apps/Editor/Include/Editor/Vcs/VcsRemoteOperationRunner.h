#pragma once

#include "VCSIntegration/IVCSIntegration.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine::Editor
{

/// Description of one remote VCS command (Push, Pull/Update, Sync) to execute off the UI thread.
struct VcsRemoteOperationRequest
{
    /// Provider display name shown in progress and log messages (for example "Git" or "SVN").
    std::string ProviderName;
    /// Imperative action name used in logs and tooltips (for example "Push", "Pull", "Update", or "Sync").
    std::string ActionLabel;
    /// Present-participle verb shown while running (for example "Pushing", "Pulling", "Updating", or "Syncing").
    std::string ProgressLabel;
    /// Optional success log line; empty logs "<ProviderName>: <ActionLabel> completed".
    std::string SuccessMessage;
    /// Fallback warning when Execute fails with an empty VCSOperationResult::Message.
    std::string FallbackFailureMessage;
    /// Runs on the background VCS remote channel; observes cancelFlag to stop early.
    std::function<VCSOperationResult(const std::atomic<bool>& cancelFlag)> Execute;
};

/// Snapshot of the active remote VCS operation for status bar rendering.
struct VcsRemoteOperationStatus
{
    bool Running = false;
    bool Canceling = false;
    std::string ProviderName;
    std::string ActionLabel;
    std::string ProgressLabel;
};

/// Runs remote VCS commands one at a time on a dedicated blocking JobChannel ("VCS remote")
/// so Push and Pull/Update never block the UI thread. Destroy before the pool.
class VcsRemoteOperationRunner final
{
  public:
    explicit VcsRemoteOperationRunner(JobSystem::WorkStealingThreadPool& pool);
    ~VcsRemoteOperationRunner();

    VcsRemoteOperationRunner(const VcsRemoteOperationRunner&) = delete;
    VcsRemoteOperationRunner& operator=(const VcsRemoteOperationRunner&) = delete;

    /// Submits `request` on the background channel when idle. Returns false without starting a
    /// duplicate command when another remote operation is running or the pool is shutting down.
    bool TryStart(VcsRemoteOperationRequest request);

    /// Signals the active operation to cancel without blocking. Safe from any thread.
    /// Returns true when an active operation was signaled.
    bool CancelActive();

    /// Signals any active operation to cancel and waits until the job finishes.
    void CancelAndWait();

    /// Monotonic revision bumped on start, cancel request, and completion.
    std::uint64_t StatusRevision() const noexcept;

    /// Copy of the active operation's state (Running == false when idle).
    VcsRemoteOperationStatus GetStatus() const;

  private:
    struct ActiveRun;
    struct ActiveTask;

    void FinishRun(const std::shared_ptr<ActiveRun>& run);

    std::unique_ptr<JobSystem::JobChannel> m_Channel;
    std::mutex m_SubmitMutex;
    mutable std::mutex m_StateMutex;
    std::shared_ptr<ActiveRun> m_ActiveRun;
    std::unique_ptr<ActiveTask> m_ActiveTask;
    std::atomic<std::uint64_t> m_StatusRevision{0};
};

/// Maps an imperative action label ("Push", "Pull", "Update", "Sync") to its progress participle.
std::string VcsProgressLabelForAction(std::string_view actionLabel);

/// Dispatches `request` to the active EditorVcsProviderRegistry remote runner.
/// Asserts, logs an error, and returns false when no host runner is bound.
bool RunVcsRemoteOperation(VcsRemoteOperationRequest request);

} // namespace GameEngine::Editor
