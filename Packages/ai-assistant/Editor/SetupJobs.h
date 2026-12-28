#pragma once

#include <cstdint>
#include <memory>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine
{
/// The AI Assistant's two job channels: setup work (the page's checks, Find it, the panel's checks)
/// and turns, which wait on child processes or the network. The surfaces that hold a channel keep it
/// alive, so the last one to close destroys it before the job system shuts down.
class SetupJobs
{
public:
    /// The setup channel on `jobs`; a new one when no surface holds one on `jobs`.
    static std::shared_ptr<JobSystem::JobChannel> Channel(JobSystem::WorkStealingThreadPool& jobs);
    /// The turn channel on `jobs`, apart from the setup channel: a turn lasts as long as its reply.
    static std::shared_ptr<JobSystem::JobChannel> TurnChannel(JobSystem::WorkStealingThreadPool& jobs);

    /// A key write of the credential store is queued. Until every queued write ends, every settings
    /// page keeps Save and Remove off, so two writes never run at once. Any thread.
    static void KeyWriteQueued();
    /// A queued key write ended, whatever its result. Any thread.
    static void KeyWriteEnded();
    /// The key writes that are queued and not ended yet. Any thread.
    static uint32_t UnfinishedKeyWrites();
};
} // namespace GameEngine
