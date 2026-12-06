#include "SetupJobs.h"

#include "JobSystem/JobChannel.h"

#include <mutex>

namespace GameEngine
{
namespace
{
// Find it and the panel's check of one connection can run at once.
constexpr uint32_t kMaxRunningJobs = 2;

std::mutex s_Mutex;
std::weak_ptr<JobSystem::JobChannel> s_Channel;
const JobSystem::WorkStealingThreadPool* s_Pool = nullptr;
} // namespace

std::shared_ptr<JobSystem::JobChannel> SetupJobs::Channel(JobSystem::WorkStealingThreadPool& jobs)
{
    std::lock_guard lock(s_Mutex);
    if (std::shared_ptr<JobSystem::JobChannel> held = s_Channel.lock(); held && s_Pool == &jobs)
        return held;
    auto channel = std::make_shared<JobSystem::JobChannel>(
        jobs, JobSystem::JobChannelDesc{.Name = "AI Assistant setup", .MaxRunning = kMaxRunningJobs});
    s_Channel = channel;
    s_Pool = &jobs;
    return channel;
}
} // namespace GameEngine
