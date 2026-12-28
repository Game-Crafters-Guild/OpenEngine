#pragma once

#include "VCSIntegration/VCSStatusPoller.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine
{

/**
 * @brief Runs the started pollers' polls one at a time as jobs on the blocking
 * channel "VCS status"; the Editor's tick calls PollWhenDue. Destroy it before
 * the pool: a poller that is still started stops in the destructor.
 */
class VCSStatusPollHost
{
public:
    explicit VCSStatusPollHost(JobSystem::WorkStealingThreadPool& pool);
    ~VCSStatusPollHost();
    VCSStatusPollHost(const VCSStatusPollHost&) = delete;
    VCSStatusPollHost& operator=(const VCSStatusPollHost&) = delete;

    /**
     * @brief Submits one poll for each started poller with no poll in flight
     * that is due at now (its interval, or a Wake after the wake cooldown).
     * Call it from one thread, once per tick.
     */
    void PollWhenDue(std::chrono::steady_clock::time_point now);

private:
    friend class VCSStatusPoller;
    struct StartedPoller;

    // Adds poller and submits its first poll at once.
    void AddAndPoll(VCSStatusPoller& poller);
    // Removes poller. Cancels its queued poll, or waits for its running poll,
    // which reads the poller until it ends.
    void Remove(VCSStatusPoller& poller);
    // Caller holds m_Mutex. A refused Submit (the pool shuts down) leaves no poll. On an inline
    // pool the poll runs here under m_Mutex, so a poll must not start or stop a poller of this host.
    void SubmitPoll(StartedPoller& started, VCSStatusPoller::DuePoll due);

    std::unique_ptr<JobSystem::JobChannel> m_Channel;
    std::mutex m_Mutex;
    std::vector<std::unique_ptr<StartedPoller>> m_Started; // guarded by m_Mutex
};

} // namespace GameEngine
