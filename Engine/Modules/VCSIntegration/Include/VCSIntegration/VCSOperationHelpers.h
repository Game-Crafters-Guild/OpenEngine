#pragma once

#include "Types/FunctionRef.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine::VCS
{

/// Formats a command timeout duration as whole seconds ("120 s") or milliseconds ("300 ms").
std::string FormatTimeoutDuration(std::chrono::milliseconds duration);

/// Formats a stop message for a remote VCS command stopped by an explicit timeout.
std::string FormatOperationTimeoutMessage(std::string_view operationPrefix,
                                          std::optional<std::chrono::milliseconds> timeout);

/// Runs `command` with `cancelFlag` bound to this thread's VCSCommandExecutor calls (with no total
/// wall-clock deadline) and translates cancellation or an explicit command timeout into VCSOperationResult.
VCSOperationResult RunRemoteCommand(const std::atomic<bool>& cancelFlag,
                                    FunctionRef<bool()> command,
                                    std::string_view operationPrefix = "Version control update");

} // namespace GameEngine::VCS
