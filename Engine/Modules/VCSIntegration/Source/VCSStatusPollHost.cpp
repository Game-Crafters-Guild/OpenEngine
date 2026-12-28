#include "VCSIntegration/VCSStatusPollHost.h"

#include "JobSystem/JobChannel.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <algorithm>
#include <utility>

namespace GameEngine
{

struct VCSStatusPollHost::StartedPoller
{
    // The poller removes itself in Stop, which its destructor calls.
    VCSStatusPoller* Poller = nullptr;
    JobSystem::TaskHandle Poll;
};

VCSStatusPollHost::VCSStatusPollHost(JobSystem::WorkStealingThreadPool& pool)
    : m_Channel(std::make_unique<JobSystem::JobChannel>(
          pool, JobSystem::JobChannelDesc{.Name = "VCS status", .MaxRunning = 1}))
{
}

VCSStatusPollHost::~VCSStatusPollHost()
{
    // No poll may outlive the channel, so a poller still started stops here.
    std::vector<VCSStatusPoller*> stillStarted;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        for (const auto& started : m_Started)
            stillStarted.push_back(started->Poller);
    }
    for (VCSStatusPoller* poller : stillStarted)
        poller->Stop();
}

void VCSStatusPollHost::PollWhenDue(std::chrono::steady_clock::time_point now)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    for (const auto& started : m_Started)
    {
        if (started->Poll.IsValid() && !started->Poll.IsDone())
            continue;
        const VCSStatusPoller::DuePoll due = started->Poller->TakeDuePoll(now);
        if (due != VCSStatusPoller::DuePoll::None)
            SubmitPoll(*started, due);
    }
}

void VCSStatusPollHost::AddAndPoll(VCSStatusPoller& poller)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Started.push_back(std::make_unique<StartedPoller>());
    m_Started.back()->Poller = &poller;
    SubmitPoll(*m_Started.back(), VCSStatusPoller::DuePoll::Interval);
}

void VCSStatusPollHost::Remove(VCSStatusPoller& poller)
{
    JobSystem::TaskHandle poll;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        const auto found = std::find_if(m_Started.begin(), m_Started.end(),
                                        [&poller](const auto& started) { return started->Poller == &poller; });
        if (found == m_Started.end())
            return;
        poll = std::move((*found)->Poll);
        m_Started.erase(found);
    }
    // Outside the lock: the next tick of the other pollers does not wait for this poll.
    if (poll.IsValid() && !poll.Cancel())
        poll.Wait();
}

void VCSStatusPollHost::SubmitPoll(StartedPoller& started, VCSStatusPoller::DuePoll due)
{
    VCSStatusPoller& poller = *started.Poller;
    started.Poll = m_Channel->Submit([&poller, due] { poller.RunPoll(due); });
}

} // namespace GameEngine
