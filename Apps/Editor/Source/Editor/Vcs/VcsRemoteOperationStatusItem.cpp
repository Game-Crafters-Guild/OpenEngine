#include "Editor/Vcs/VcsRemoteOperationStatusItem.h"

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "Editor/Vcs/VcsRemoteOperationRunner.h"

#include <cstdint>
#include <string>
#include <utility>

namespace GameEngine::Editor
{
namespace
{

StatusBarItemDisplay VcsRemoteOperationStatusDisplay(const VcsRemoteOperationStatus& status)
{
    if (!status.Running)
        return {};

    const std::string provider = status.ProviderName.empty() ? std::string("VCS") : status.ProviderName;
    const std::string action = status.ActionLabel.empty() ? std::string("operation") : status.ActionLabel;
    if (status.Canceling)
    {
        return {provider + ": Canceling " + action + "...",
                "Stopping " + provider + " " + action + "; clears when the command exits."};
    }

    const std::string progress = status.ProgressLabel.empty() ? std::string("Working") : status.ProgressLabel;
    return {provider + ": " + progress + "... (Cancel)",
            "Click to cancel " + provider + " " + action + "."};
}

void PollVcsRemoteStatus(VcsRemoteOperationRunner* runner,
                         VcsRemoteOperationRunner*& lastRunner,
                         std::uint64_t& lastRevision,
                         StatusBarItemDisplay& display)
{
    const std::uint64_t revision = runner ? runner->StatusRevision() : 0;
    if (runner == lastRunner && revision == lastRevision)
        return;
    lastRunner = runner;
    lastRevision = revision;
    display = runner ? VcsRemoteOperationStatusDisplay(runner->GetStatus()) : StatusBarItemDisplay{};
}

} // namespace

StatusBarItem MakeVcsRemoteOperationStatusItem(std::function<VcsRemoteOperationRunner*()> runnerProvider)
{
    return StatusBarItem{
        "VcsRemoteOperation",
        [runnerProvider, lastRunner = static_cast<VcsRemoteOperationRunner*>(nullptr),
         lastRevision = std::uint64_t{0}](StatusBarItemDisplay& display) mutable {
            PollVcsRemoteStatus(runnerProvider ? runnerProvider() : nullptr, lastRunner, lastRevision, display);
        },
        [runnerProvider = std::move(runnerProvider)]() {
            if (VcsRemoteOperationRunner* const runner = runnerProvider ? runnerProvider() : nullptr)
                (void)runner->CancelActive();
        }};
}

void RegisterVcsRemoteOperationStatusItem(StatusBarItemRegistry& registry)
{
    registry.Register(MakeVcsRemoteOperationStatusItem(
        []() { return EditorVcsProviderRegistry::Get().RemoteOperationRunner(); }));
}

} // namespace GameEngine::Editor
