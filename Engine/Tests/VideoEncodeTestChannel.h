#pragma once

#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"

namespace GameEngine::Video::Tests
{

// A pool of two workers and the "Video encode" channel the recorder tests record on. Declare it before the
// recorder: the recorder must be destroyed before the channel, and the channel before the pool.
struct TestEncodeChannel
{
    JobSystem::WorkStealingThreadPool Pool{2};
    JobSystem::JobChannel Channel{Pool, JobSystem::JobChannelDesc{.Name = "Video encode", .MaxRunning = 1}};
};

} // namespace GameEngine::Video::Tests
