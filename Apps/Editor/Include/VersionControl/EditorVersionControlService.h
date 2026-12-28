#pragma once

#include "Editor/Vcs/VcsRemoteOperationRunner.h"
#include "Events/Event.h"
#include "VCSIntegration/VCSStatusPollHost.h"
#include "VersionControl/SceneVersionControl.h"

#include <filesystem>
#include <functional>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine
{

class IVCSIntegration;
struct EditorContext;

// Owns Editor-side initialization/shutdown of the VCS integrations registered
// with EditorVcsProviderRegistry, and broadcasts status-change notifications
// to any number of UI listeners. On provider (re)registration — a package
// module loading or hot-reloading — the active connection is torn down and
// re-detected (a loud disconnect-reconnect; listeners survive).
class EditorVersionControlService final
{
  public:
    using Listener = std::function<void()>;
    // Registration handle: unsubscribes when destroyed, and does nothing if the
    // service died first. Subscribers are UI panels, which the editor destroys
    // *after* the service, so outliving the service is the normal case here
    // rather than a misuse to guard against.
    using Subscription = EventSubscription;

    // The integrations' status polls run on a channel of pool, which must
    // outlive the service.
    explicit EditorVersionControlService(JobSystem::WorkStealingThreadPool& pool);
    ~EditorVersionControlService();

    EditorVersionControlService(const EditorVersionControlService&) = delete;
    EditorVersionControlService& operator=(const EditorVersionControlService&) = delete;

    void InitializeForProject(const std::filesystem::path& projectRoot);
    void Shutdown();

    // One-shot: every VCS provider had its chance to register (the package
    // module load pass finished, or can never produce providers). Until this
    // fires, InitializeForProject only records the project root — the FIRST
    // workspace detection is deferred so a later-ordered provider can never
    // transiently claim a workspace whose real (earlier-ordered) provider is
    // still loading, e.g. SVN claiming a mixed .git+.svn workspace before the
    // git-vcs package module registered. Runs the deferred detection itself.
    void NotifyProvidersReady();

    // Submits the status polls that are due, then runs the work that provider (re)registration
    // defers: the disconnect of a replaced integration and a new detection. That work deadlocks
    // under the loader lock, where registration runs. The editor calls this once per frame.
    // It also carries the version control state of the active scene on.
    void PumpDeferredWork();

    // Subscribe to "VCS status changed" notifications (may come from a status poll on a job thread).
    // Caller is responsible for marshaling to UI thread (e.g. via PostAction).
    // Unsubscribing does not wait for a callback already running in a status
    // poll, so a subscriber that can be destroyed mid-callback needs its own
    // guard as well.
    [[nodiscard]] Subscription AddListener(Listener cb);

    // What version control says about the active scene file.
    Editor::SceneVersionControl& Scene() { return m_Scene; }
    // The state that a panel with `context` shows: null without a service, and in a UI replay.
    static Editor::SceneVersionControl* SceneOf(const EditorContext* context);

  private:
    void Broadcast();
    // The part of PumpDeferredWork that provider (re)registration defers.
    void RunDeferredProviderWork();
    // Ends the jobs that read a provider. Call it before a provider shuts down.
    void StopProviderJobs();
    // Shuts down every registered integration without touching listeners.
    void ShutdownIntegrations();
    // Detect + initialize for the current project root (listeners survive).
    void ReinitializeProviders();

    Event<> m_StatusChanged;
    std::filesystem::path m_ProjectRoot;

    // Registration-observer deferrals (main-thread only: registrations and
    // the pump both run there).
    std::vector<IVCSIntegration*> m_PendingDisconnects;
    bool m_ReinitPending = false;
    // Detection gate (see NotifyProvidersReady). Main thread only.
    bool m_ProvidersReady = false;
    // Destroyed after Shutdown() stopped all three; the pool outlives this service.
    Editor::VcsRemoteOperationRunner m_RemoteOperations;
    VCSStatusPollHost m_StatusPolls;
    Editor::SceneVersionControl m_Scene;
};

} // namespace GameEngine
