#pragma once

#include "VCSIntegration/VCSCommandExecutor.h"

#include <atomic>
#include <chrono>
#include <optional>

namespace GameEngine
{

// Binds a remote operation's cancel flag (and optional default timeout) on this thread so
// VCSCommandExecutor honors cancellation for providers whose executors take no cancel flag
// and records the stop reason and timeout duration of a stopped command.
class ScopedRemoteCommandScope
{
public:
    explicit ScopedRemoteCommandScope(
        const std::atomic<bool>& cancelFlag,
        std::optional<std::chrono::milliseconds> defaultTimeout = std::nullopt) noexcept;
    ~ScopedRemoteCommandScope() noexcept;

    ScopedRemoteCommandScope(const ScopedRemoteCommandScope&) = delete;
    ScopedRemoteCommandScope& operator=(const ScopedRemoteCommandScope&) = delete;

    VCSCommandExecutor::StopReason LastStopReason() const noexcept { return m_LastStopReason; }
    std::optional<std::chrono::milliseconds> LastTimeout() const noexcept { return m_LastTimeout; }

    static const std::atomic<bool>* CurrentCancelFlag() noexcept;
    static std::optional<std::chrono::milliseconds> CurrentDefaultTimeout() noexcept;
    static void RecordStop(VCSCommandExecutor::StopReason reason,
                           std::optional<std::chrono::milliseconds> timeout) noexcept;

private:
    const std::atomic<bool>* m_CancelFlag = nullptr;
    std::optional<std::chrono::milliseconds> m_DefaultTimeout;
    VCSCommandExecutor::StopReason m_LastStopReason = VCSCommandExecutor::StopReason::None;
    std::optional<std::chrono::milliseconds> m_LastTimeout;
    ScopedRemoteCommandScope* m_Previous = nullptr;
};

} // namespace GameEngine
