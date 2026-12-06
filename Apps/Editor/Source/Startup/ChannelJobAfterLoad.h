#pragma once

#include "Assets/AssetManager.h"
#include "JobSystem/TaskHandle.h"
#include "Types/Types.h"

#include <functional>
#include <mutex>

namespace JobSystem
{
class JobChannel;
} // namespace JobSystem

namespace GameEngine
{

// Runs a job on a channel after an asset load completes, so that no channel thread waits for the load.
// Stop refuses a job that is not queued yet and waits for the job that is.
class ChannelJobAfterLoad
{
  public:
    using Job = std::function<void(const SharedPtr<Asset>&)>;

    ChannelJobAfterLoad() = default;
    ChannelJobAfterLoad(const ChannelJobAfterLoad&) = delete;
    ChannelJobAfterLoad& operator=(const ChannelJobAfterLoad&) = delete;
    // Calls Stop, so a load that completes after the object is gone queues no job.
    ~ChannelJobAfterLoad();

    // Returns the callback for LoadAsset. When the load succeeds, the callback queues `job` with the asset on
    // `channel`. The callback can run on any thread, also inline inside LoadAsset. Call Then once per object.
    // Call Stop before `channel`, or the data that `job` reads, is destroyed.
    AssetLoadResultCallback Then(JobSystem::JobChannel& channel, Job job);

    // After Stop, no job is queued, and the job that was queued or running has finished.
    // Call Stop from the thread that owns the object, never from a job on `channel`: Stop waits for the queued job,
    // and a job that waits on a job of its own channel never returns.
    void Stop();

  private:
    struct State
    {
        std::mutex Mutex;
        bool Stopped = false;
        JobSystem::TaskHandle Queued;
    };
    SharedPtr<State> m_State = MakeShared<State>();
};

} // namespace GameEngine
