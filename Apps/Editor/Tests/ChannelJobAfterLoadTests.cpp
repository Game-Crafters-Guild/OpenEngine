// ChannelJobAfterLoad: the editor's startup shader preload queues its channel job from the load's callback.
// A load that has not completed holds no channel thread, and a load that fails, or completes after Stop or after
// the object is gone, queues nothing.
#include "Startup/ChannelJobAfterLoad.h"

#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <semaphore>
#include <thread>

using namespace std::chrono_literals;

namespace GameEngine::Tests
{
namespace
{

Result<SharedPtr<Asset>, AssetError> Loaded()
{
    return Result<SharedPtr<Asset>, AssetError>(SharedPtr<Asset>{});
}

} // namespace

// The channel has one running slot. Another job of the channel runs while the load is still open, and the
// continuation runs on a channel thread once the load completes.
TEST(ChannelJobAfterLoadTest, ALoadThatIsStillOpenHoldsNoChannelThread)
{
    JobSystem::WorkStealingThreadPool pool(2);
    JobSystem::JobChannel channel(pool, {.Name = "Test startup", .MaxRunning = 1});
    ChannelJobAfterLoad preload;
    std::atomic<int> runs{0};
    std::atomic<std::thread::id> runThread{};
    const AssetLoadResultCallback onLoaded = preload.Then(channel, [&](const SharedPtr<Asset>&) {
        runThread.store(std::this_thread::get_id());
        runs.fetch_add(1);
    });

    std::binary_semaphore otherRan{0};
    JobSystem::TaskHandle other = channel.Submit([&otherRan]() { otherRan.release(); });
    EXPECT_TRUE(otherRan.try_acquire_for(10s));

    onLoaded(Loaded());
    preload.Stop();
    EXPECT_EQ(runs.load(), 1);
    EXPECT_NE(runThread.load(), std::this_thread::get_id());
    other.Wait();
}

// Shutdown calls Stop before it destroys what the job reads; a load that completes later must not queue it.
TEST(ChannelJobAfterLoadTest, ALoadThatCompletesAfterStopQueuesNoJob)
{
    JobSystem::WorkStealingThreadPool pool(2);
    JobSystem::JobChannel channel(pool, {.Name = "Test startup", .MaxRunning = 1});
    ChannelJobAfterLoad preload;
    std::atomic<int> runs{0};
    const AssetLoadResultCallback onLoaded =
        preload.Then(channel, [&runs](const SharedPtr<Asset>&) { runs.fetch_add(1); });

    preload.Stop();
    onLoaded(Loaded());
    std::atomic<bool> laterRan{false};
    channel.Submit([&laterRan]() { laterRan.store(true); }).Wait();
    EXPECT_TRUE(laterRan.load());
    EXPECT_EQ(runs.load(), 0);
}

// A failed load gives the callback an error and no asset; the job must not run.
TEST(ChannelJobAfterLoadTest, AFailedLoadQueuesNoJob)
{
    JobSystem::WorkStealingThreadPool pool(2);
    JobSystem::JobChannel channel(pool, {.Name = "Test startup", .MaxRunning = 1});
    ChannelJobAfterLoad preload;
    std::atomic<int> runs{0};
    const AssetLoadResultCallback onLoaded =
        preload.Then(channel, [&runs](const SharedPtr<Asset>&) { runs.fetch_add(1); });

    onLoaded(Result<SharedPtr<Asset>, AssetError>(AssetError::Missing));
    preload.Stop();
    EXPECT_EQ(runs.load(), 0);
}

// An owner destroyed without a call to Stop: a load that completes later must not queue the job.
TEST(ChannelJobAfterLoadTest, ALoadThatCompletesAfterTheObjectIsGoneQueuesNoJob)
{
    JobSystem::WorkStealingThreadPool pool(2);
    JobSystem::JobChannel channel(pool, {.Name = "Test startup", .MaxRunning = 1});
    std::atomic<int> runs{0};
    AssetLoadResultCallback onLoaded;
    {
        ChannelJobAfterLoad preload;
        onLoaded = preload.Then(channel, [&runs](const SharedPtr<Asset>&) { runs.fetch_add(1); });
    }

    onLoaded(Loaded());
    std::atomic<bool> laterRan{false};
    channel.Submit([&laterRan]() { laterRan.store(true); }).Wait();
    EXPECT_TRUE(laterRan.load());
    EXPECT_EQ(runs.load(), 0);
}

} // namespace GameEngine::Tests
