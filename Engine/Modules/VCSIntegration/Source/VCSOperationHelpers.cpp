#include "VCSIntegration/VCSOperationHelpers.h"

#include "ScopedRemoteCommandScope.h"

namespace GameEngine
{
namespace
{

thread_local ScopedRemoteCommandScope* s_ActiveRemoteScope = nullptr;

} // namespace

ScopedRemoteCommandScope::ScopedRemoteCommandScope(
    const std::atomic<bool>& cancelFlag,
    std::optional<std::chrono::milliseconds> defaultTimeout) noexcept
    : m_CancelFlag(&cancelFlag)
    , m_DefaultTimeout(defaultTimeout)
    , m_Previous(s_ActiveRemoteScope)
{
    s_ActiveRemoteScope = this;
}

ScopedRemoteCommandScope::~ScopedRemoteCommandScope() noexcept
{
    s_ActiveRemoteScope = m_Previous;
}

const std::atomic<bool>* ScopedRemoteCommandScope::CurrentCancelFlag() noexcept
{
    return s_ActiveRemoteScope != nullptr ? s_ActiveRemoteScope->m_CancelFlag : nullptr;
}

std::optional<std::chrono::milliseconds> ScopedRemoteCommandScope::CurrentDefaultTimeout() noexcept
{
    return s_ActiveRemoteScope != nullptr ? s_ActiveRemoteScope->m_DefaultTimeout : std::nullopt;
}

void ScopedRemoteCommandScope::RecordStop(VCSCommandExecutor::StopReason reason,
                                          std::optional<std::chrono::milliseconds> timeout) noexcept
{
    if (s_ActiveRemoteScope == nullptr || reason == VCSCommandExecutor::StopReason::None)
        return;
    s_ActiveRemoteScope->m_LastStopReason = reason;
    s_ActiveRemoteScope->m_LastTimeout =
        reason == VCSCommandExecutor::StopReason::TimedOut ? timeout : std::nullopt;
}

namespace VCS
{

std::string FormatTimeoutDuration(std::chrono::milliseconds duration)
{
    const long long ms = duration.count();
    if (ms >= 1000 && ms % 1000 == 0)
        return std::to_string(ms / 1000) + " s";
    return std::to_string(ms) + " ms";
}

std::string FormatOperationTimeoutMessage(std::string_view operationPrefix,
                                          std::optional<std::chrono::milliseconds> timeout)
{
    if (timeout && *timeout > std::chrono::milliseconds::zero())
    {
        return std::string(operationPrefix) + " timed out after " + FormatTimeoutDuration(*timeout) +
               " and was stopped.";
    }
    return std::string(operationPrefix) + " timed out and was stopped.";
}

VCSOperationResult RunRemoteCommand(const std::atomic<bool>& cancelFlag,
                                    FunctionRef<bool()> command,
                                    std::string_view operationPrefix)
{
    if (cancelFlag.load(std::memory_order_acquire))
        return {VCSOperationOutcome::Canceled, {}};

    const ScopedRemoteCommandScope remoteScope(cancelFlag);
    if (command())
        return {VCSOperationOutcome::Succeeded, {}};

    if (remoteScope.LastStopReason() == VCSCommandExecutor::StopReason::Cancelled ||
        cancelFlag.load(std::memory_order_acquire))
    {
        return {VCSOperationOutcome::Canceled, {}};
    }

    if (remoteScope.LastStopReason() == VCSCommandExecutor::StopReason::TimedOut)
    {
        return {VCSOperationOutcome::TimedOut,
                FormatOperationTimeoutMessage(operationPrefix, remoteScope.LastTimeout())};
    }

    return {VCSOperationOutcome::Failed, {}};
}

} // namespace VCS

} // namespace GameEngine
