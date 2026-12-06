#pragma once

#include <memory>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine
{
/// The AI Assistant's one job channel for setup work (Find it, the panel's checks), which waits
/// on child processes. The surfaces that hold it keep it alive, so the last one to close
/// destroys it before the job system shuts down.
class SetupJobs
{
public:
    /// The channel on `jobs`; a new one when no surface holds a channel on `jobs`.
    static std::shared_ptr<JobSystem::JobChannel> Channel(JobSystem::WorkStealingThreadPool& jobs);
};
} // namespace GameEngine
