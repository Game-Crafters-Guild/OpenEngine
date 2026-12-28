#include "VersionControl/EditorVersionControlService.h"

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "EditorContext.h"
#include "Logger/Logger.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <chrono>
#include <utility>

namespace GameEngine
{

EditorVersionControlService::EditorVersionControlService(JobSystem::WorkStealingThreadPool& pool)
    : m_RemoteOperations(pool)
    , m_StatusPolls(pool)
    , m_Scene(pool)
{
    auto& registry = Editor::EditorVcsProviderRegistry::Get();
    registry.SetRemoteOperationRunner(&m_RemoteOperations);

    // A registration after startup runs in a package module's static init, under the Windows
    // loader lock, so the observer only records the work: a shutdown waits for a running status
    // poll and Initialize starts processes. PumpDeferredWork runs it at the next frame.
    registry.SetRegistrationObserver(
        [this](const Editor::EditorVcsProviderDescriptor& descriptor,
               IVCSIntegration* replacedIntegration) {
            if (replacedIntegration)
            {
                Logger::Log::Info("VCS: provider '{}' replaced by module reload; "
                                  "previous integration disconnects next frame",
                                  descriptor.TypeId);
                m_PendingDisconnects.push_back(replacedIntegration);
            }
            m_ReinitPending = true;
        });
}

EditorVersionControlService::~EditorVersionControlService()
{
    auto& registry = Editor::EditorVcsProviderRegistry::Get();
    registry.SetRegistrationObserver({});
    if (registry.RemoteOperationRunner() == &m_RemoteOperations)
        registry.SetRemoteOperationRunner(nullptr);
    Shutdown();
}

EditorVersionControlService::Subscription
EditorVersionControlService::AddListener(Listener cb)
{
    return m_StatusChanged.Subscribe(std::move(cb));
}

Editor::SceneVersionControl* EditorVersionControlService::SceneOf(const EditorContext* context)
{
    return context && !context->UIReplayActive && context->VcsService ? &context->VcsService->Scene() : nullptr;
}

void EditorVersionControlService::Broadcast()
{
    m_Scene.NotifyStatusPolled();
    // Invoke keeps the subscriber list alive through a local shared_ptr, so a
    // status poll already inside here does not follow freed state if the
    // service is destroyed mid-broadcast.
    m_StatusChanged.Invoke();
}

void EditorVersionControlService::NotifyProvidersReady()
{
    if (m_ProvidersReady)
        return;
    m_ProvidersReady = true;

    // This reinit answers every registration that arrived while detection was
    // gated — consume the pending flag so the next pump doesn't immediately
    // disconnect-reconnect the provider initialized here.
    m_ReinitPending = false;
    if (!m_ProjectRoot.empty())
        ReinitializeProviders();
}

void EditorVersionControlService::PumpDeferredWork()
{
    // Polls are due by time, so every tick checks them, also a tick with no
    // deferred work.
    m_StatusPolls.PollWhenDue(std::chrono::steady_clock::now());
    RunDeferredProviderWork();
    // Last, so the scene never asks a provider that this tick shuts down.
    m_Scene.Update();
}

void EditorVersionControlService::RunDeferredProviderWork()
{
    if (m_PendingDisconnects.empty() && !m_ReinitPending)
        return;

    std::vector<IVCSIntegration*> disconnects;
    disconnects.swap(m_PendingDisconnects);
    // Detection stays gated until every provider had its chance to register;
    // the request stays armed meanwhile (NotifyProvidersReady consumes it).
    const bool reinit = m_ReinitPending && m_ProvidersReady;
    if (reinit)
        m_ReinitPending = false;

    if (!disconnects.empty())
        StopProviderJobs();

    for (IVCSIntegration* replaced : disconnects)
    {
        if (replaced)
            replaced->Shutdown();
    }

    // Re-detect so a provider arriving after project open (package modules
    // load then) can still claim the workspace. A loud disconnect-reconnect
    // of the active provider is acceptable on module reload.
    if (reinit && !m_ProjectRoot.empty())
        ReinitializeProviders();
}

void EditorVersionControlService::StopProviderJobs()
{
    m_RemoteOperations.CancelAndWait();
    m_Scene.StopJobs();
}

void EditorVersionControlService::ShutdownIntegrations()
{
    StopProviderJobs();

    // Shut down every registered integration to allow clean re-init (e.g.
    // when switching projects or VCS types).
    for (const auto& provider : Editor::EditorVcsProviderRegistry::Get().Snapshot())
        provider.Integration().Shutdown();
}

void EditorVersionControlService::Shutdown()
{
    // Subscriptions deliberately survive: this also runs on the project-switch
    // path (InitializeForProject), where the same panels go on observing the
    // next project. Each subscriber unsubscribes when it is destroyed.
    //
    // So a late broadcast raised while an integration is shutting down does
    // reach the subscribers, which clearing the list used to prevent. That is
    // safe because every subscriber carries a liveness flag it clears before it
    // dies — not because the editor happens to destroy this service before the
    // panels. Do not reintroduce the clear: on the project-switch path it is
    // what silently unsubscribed every panel for the rest of the session.
    ShutdownIntegrations();
    m_ProjectRoot.clear();
}

void EditorVersionControlService::InitializeForProject(const std::filesystem::path& projectRoot)
{
    Shutdown();

    if (projectRoot.empty())
        return;

    m_ProjectRoot = projectRoot;
    if (!m_ProvidersReady)
    {
        Logger::Log::Info("VCS: project '{}' recorded; workspace detection deferred until "
                          "package providers finish loading",
                          projectRoot.string());
        return;
    }
    ReinitializeProviders();
}

void EditorVersionControlService::ReinitializeProviders()
{
    ShutdownIntegrations();

    if (m_ProjectRoot.empty())
        return;

    auto& registry = Editor::EditorVcsProviderRegistry::Get();
    const std::string typeId = registry.DetectWorkspace(m_ProjectRoot);
    if (typeId.empty())
        return;

    Editor::EditorVcsProviderDescriptor provider;
    if (!registry.TryGet(typeId, provider))
        return;

    if (provider.Initialize(m_ProjectRoot, m_StatusPolls, [this]() { Broadcast(); }))
    {
        // The one success line for the whole claim path — first detection,
        // gate-open detection, and re-detects all land here.
        Logger::Log::Info("VCS: provider '{}' claimed workspace {}", typeId, m_ProjectRoot.string());
        // Until the first poll ends, listeners read an empty ("Clean") snapshot. RefreshStatus asks
        // for a poll at the next tick; its end fires the status-changed callback, which broadcasts.
        if (provider.Integration)
            provider.Integration().RefreshStatus();
        Broadcast(); // initial refresh for the newly-connected repository
    }
    else
    {
        Logger::Log::Warning("VCS: provider '{}' detected the workspace but failed to "
                             "initialize for {}",
                             typeId, m_ProjectRoot.string());
    }
}

} // namespace GameEngine
