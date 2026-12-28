#pragma once

#include "Editor/Registries/StatusBarItemRegistry.h"

#include <functional>

namespace GameEngine::Editor
{

class VcsRemoteOperationRunner;

/// Builds the status bar item backed by `runnerProvider` with click-to-cancel wiring.
StatusBarItem MakeVcsRemoteOperationStatusItem(std::function<VcsRemoteOperationRunner*()> runnerProvider);

/// Registers the editor's VCS remote-operation status bar item reading EditorVcsProviderRegistry.
void RegisterVcsRemoteOperationStatusItem(StatusBarItemRegistry& registry);

} // namespace GameEngine::Editor
