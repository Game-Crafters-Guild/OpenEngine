#pragma once

#include "JobSystem/TaskHandle.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace JobSystem {
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine {

// The Unity import window's background phases (read a bundle, convert, move into the project).
// They run one at a time, in the order started, on the "Unity import" channel's blocking thread:
// each waits on the disk, and a conversion runs for minutes.
class UnityImportJobs {
public:
    UnityImportJobs();
    ~UnityImportJobs();
    UnityImportJobs(const UnityImportJobs&) = delete;
    UnityImportJobs& operator=(const UnityImportJobs&) = delete;

    // Queues `phase` behind the phases started before it and returns at once; the first call makes
    // the channel on `pool`. A throw from `phase` ends there: `onFailed` gets its text on the job.
    // False when the pool refuses the job (it shuts down): the phase never runs.
    bool Start(JobSystem::WorkStealingThreadPool& pool, std::function<void()> phase,
               std::function<void(const std::string&)> onFailed);

    // Sets the cancel flag, then waits until every started phase has ended. For teardown:
    // a phase runs this module's code and writes into the window that started it.
    void CancelAndWait();

    // Set by CancelAndWait; a phase reads it to stop early.
    const std::atomic<bool>& CancelRequested() const { return m_CancelRequested; }

private:
    std::unique_ptr<JobSystem::JobChannel> m_Channel;
    std::vector<JobSystem::TaskHandle> m_Phases;
    std::atomic<bool> m_CancelRequested{false};
};

} // namespace GameEngine
