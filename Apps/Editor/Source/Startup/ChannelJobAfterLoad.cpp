#include "Startup/ChannelJobAfterLoad.h"

#include "JobSystem/JobChannel.h"

#include <utility>

namespace GameEngine
{

ChannelJobAfterLoad::~ChannelJobAfterLoad()
{
    Stop();
}

AssetLoadResultCallback ChannelJobAfterLoad::Then(JobSystem::JobChannel& channel, Job job)
{
    return [state = m_State, &channel, job = std::move(job)](Result<SharedPtr<Asset>, AssetError> result) {
        if (!result.IsOk())
            return;
        // The lock keeps Stop from passing between the check and the store of the handle.
        std::lock_guard lock(state->Mutex);
        if (state->Stopped)
            return;
        state->Queued = channel.Submit([job, asset = result.Value()]() { job(asset); });
    };
}

void ChannelJobAfterLoad::Stop()
{
    JobSystem::TaskHandle queued;
    {
        std::lock_guard lock(m_State->Mutex);
        m_State->Stopped = true;
        queued = std::move(m_State->Queued);
    }
    if (queued.IsValid())
        queued.Wait();
}

} // namespace GameEngine
