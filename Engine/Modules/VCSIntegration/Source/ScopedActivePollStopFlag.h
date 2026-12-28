#pragma once

#include <atomic>

namespace GameEngine
{

// Binds a poller's stop flag for one poll on this thread so VCSCommandExecutor
// ends an in-flight command when Stop() is called.
class ScopedActivePollStopFlag
{
public:
    explicit ScopedActivePollStopFlag(const std::atomic<bool>& stopFlag) noexcept;
    ~ScopedActivePollStopFlag() noexcept;

    ScopedActivePollStopFlag(const ScopedActivePollStopFlag&) = delete;
    ScopedActivePollStopFlag& operator=(const ScopedActivePollStopFlag&) = delete;

    // Stop flag of the VCSStatusPoller poll running on this thread, or nullptr outside a poll.
    static const std::atomic<bool>* Current() noexcept;

private:
    const std::atomic<bool>* m_Previous = nullptr;
};

} // namespace GameEngine
