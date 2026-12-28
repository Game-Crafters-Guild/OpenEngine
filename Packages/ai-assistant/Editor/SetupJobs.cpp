#include "SetupJobs.h"

#include "JobSystem/JobChannel.h"

#include <atomic>
#include <mutex>

namespace GameEngine
{
namespace
{
// The page's check, Find it, the panel's setup check and its tools check can run at once.
constexpr uint32_t kMaxRunningSetupJobs = 4;
// Two panels' turns can run at once; a third waits for one of them.
constexpr uint32_t kMaxRunningTurns = 2;

// One shared channel and the pool it runs on, held weakly: the surfaces own it.
struct HeldChannel
{
    std::weak_ptr<JobSystem::JobChannel> Channel;
    const JobSystem::WorkStealingThreadPool* Pool = nullptr;
};

std::mutex s_Mutex;
HeldChannel s_Setup;
HeldChannel s_Turns;
std::atomic<uint32_t> s_UnfinishedKeyWrites{0};

// The channel `held` keeps on `jobs`, or a new one named `name` with `maxRunning` jobs at once.
std::shared_ptr<JobSystem::JobChannel> ChannelOf(HeldChannel& held, JobSystem::WorkStealingThreadPool& jobs,
                                                 const char* name, uint32_t maxRunning)
{
    std::lock_guard lock(s_Mutex);
    if (std::shared_ptr<JobSystem::JobChannel> channel = held.Channel.lock(); channel && held.Pool == &jobs)
        return channel;
    auto channel =
        std::make_shared<JobSystem::JobChannel>(jobs, JobSystem::JobChannelDesc{.Name = name, .MaxRunning = maxRunning});
    held.Channel = channel;
    held.Pool = &jobs;
    return channel;
}
} // namespace

std::shared_ptr<JobSystem::JobChannel> SetupJobs::Channel(JobSystem::WorkStealingThreadPool& jobs)
{
    return ChannelOf(s_Setup, jobs, "AI Assistant setup", kMaxRunningSetupJobs);
}

std::shared_ptr<JobSystem::JobChannel> SetupJobs::TurnChannel(JobSystem::WorkStealingThreadPool& jobs)
{
    return ChannelOf(s_Turns, jobs, "AI Assistant turns", kMaxRunningTurns);
}

void SetupJobs::KeyWriteQueued()
{
    s_UnfinishedKeyWrites.fetch_add(1, std::memory_order_acq_rel);
}

void SetupJobs::KeyWriteEnded()
{
    s_UnfinishedKeyWrites.fetch_sub(1, std::memory_order_acq_rel);
}

uint32_t SetupJobs::UnfinishedKeyWrites()
{
    return s_UnfinishedKeyWrites.load(std::memory_order_acquire);
}
} // namespace GameEngine
