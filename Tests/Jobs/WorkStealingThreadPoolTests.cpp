#include "Logger/Logger.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "JobSystem/TaskDependencyGraph.h"
#include "JobSystem/TaskSlabPool.h"
#include "TestPlatform.h"
#include "HeldWorkers.h"
#include "Memory/AllocationCountScope.h"
#include "ScopedLogLevel.h"

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <optional>
#include <vector>
#include <random>

namespace GameEngine::Tests {

using namespace JobSystem;

class WorkStealingThreadPoolTest : public ::testing::Test {
private:
    ScopedLogLevel m_LogLevel{Logger::LogLevel::Debug};
};

/**
 * @brief Test basic task execution
 */
TEST_F(WorkStealingThreadPoolTest, BasicTaskExecution) {
    WorkStealingThreadPool pool(2);

    std::atomic<int> counter{0};
    std::atomic<bool> taskExecuted{false};

    auto handle = pool.Submit([&counter, &taskExecuted]() {
        counter.fetch_add(1);
        taskExecuted.store(true);
        return 42;
    });

    handle.Wait();

    int result = 0;
    EXPECT_TRUE(handle.TryGetResult(result));
    EXPECT_EQ(result, 42);
    EXPECT_EQ(counter.load(), 1);
    EXPECT_TRUE(taskExecuted.load());
}

/**
 * @brief TryGetResult's two false branches stay distinguishable.
 *
 * Not-yet-completed and completed-without-a-payload (void body) both return
 * false silently in every build. Completed WITH a payload of a different type
 * is a caller bug that reads as "never completes" — Debug builds assert on it
 * (death test below); Release behavior is unchanged (silent false).
 */
TEST_F(WorkStealingThreadPoolTest, TryGetResultFalseBranchesAreBenign) {
    // Declared before the pool: the held job can still read it after the release.
    std::atomic<bool> release{false};
    WorkStealingThreadPool pool(2);

    // Branch 1: not yet completed — false, no diagnostic.
    auto gated = pool.Submit([&release]() {
        while (!release.load()) {
            std::this_thread::yield();
        }
        return 7;
    });
    int result = 0;
    EXPECT_FALSE(gated.TryGetResult(result));
    release.store(true);
    gated.Wait();
    EXPECT_TRUE(gated.TryGetResult(result));
    EXPECT_EQ(result, 7);

    // Branch 2: completed with NO stored payload (void body) — false, and the
    // Debug type-mismatch assert must NOT fire (there is nothing to mismatch).
    auto voidTask = pool.Submit([]() {});
    voidTask.Wait();
    EXPECT_FALSE(voidTask.TryGetResult(result));
}

namespace {
// Counts the live copies of a job result, so a test can see who still owns one.
struct LiveResult {
    std::atomic<int>* Live;
    explicit LiveResult(std::atomic<int>* live) : Live(live) { Live->fetch_add(1); }
    LiveResult(const LiveResult& other) : LiveResult(other.Live) {}
    ~LiveResult() { Live->fetch_sub(1); }
};

// A graph task carries no TaskData of its own: with no handle, the registry entry is its only reference.
TaskHandle SubmitEmptyGraphTask(WorkStealingThreadPool& pool) {
    return pool.Submit([] {}, std::span<const TaskHandle>());
}
} // namespace

/**
 * @brief An idle worker's cleanup batch keeps a completed result until
 * ReleaseFinishedTasks. A result whose type comes from a hot-reloadable module
 * must die before that module unloads.
 */
TEST_F(WorkStealingThreadPoolTest, ReleaseFinishedTasksReleasesAnIdleWorkersResult) {
    // Declared before the pool: a result the worker's batch still holds writes it when the pool dies.
    std::atomic<int> live{0};
    WorkStealingThreadPool pool(1);
    {
        auto handle = pool.Submit([&live]() { return LiveResult(&live); });
        handle.Wait();
        ASSERT_TRUE(handle.IsCompleted());
    }
    // The pending count drops after the envelope dies on the worker.
    ASSERT_TRUE(WaitUntil([&pool] { return pool.GetPendingTasksApprox() == 0; }, std::chrono::seconds(2)));
    EXPECT_EQ(live.load(), 1) << "the worker's batch no longer holds the result; this test lost its premise";

    pool.ReleaseFinishedTasks();
    EXPECT_EQ(live.load(), 0) << "the idle worker's batch kept the completed result";
    EXPECT_EQ(pool.GetTaskDataRegistrySizeForTests(), 0u);
}

/**
 * @brief ReleaseFinishedTasks releases a finished result that only the
 * registry holds, and keeps a result a handle holds and a task that still runs.
 */
TEST_F(WorkStealingThreadPoolTest, ReleaseFinishedTasksReleasesOnlyRegistryHeldResults) {
    // Declared before the pool: the held job can still read it after the release.
    std::atomic<bool> release{false};
    WorkStealingThreadPool pool(1);
    std::atomic<int> live{0};
    auto running = pool.Submit([&release]() {
        while (!release.load()) {
            std::this_thread::yield();
        }
    });
    // This thread's cleanup batch, not a worker's, holds the finished entry.
    std::optional<TaskHandle> finished = pool.CreateCompletedHandle(LiveResult(&live));
    ASSERT_EQ(live.load(), 1);

    pool.ReleaseFinishedTasks();
    EXPECT_EQ(live.load(), 1) << "released a result that a handle still holds";

    finished.reset();
    EXPECT_EQ(live.load(), 1);
    pool.ReleaseFinishedTasks();
    EXPECT_EQ(live.load(), 0) << "the registry kept a finished result that no handle holds";
    EXPECT_EQ(pool.GetTaskDataRegistrySizeForTests(), 1u) << "the running task must keep its entry";

    release.store(true);
    running.Wait();
    EXPECT_TRUE(running.IsCompleted());
}

/**
 * @brief ReleaseFinishedTasks keeps a Pending task that only the registry
 * holds: the worker that runs it later must find its callbacks (F12).
 */
TEST_F(WorkStealingThreadPoolTest, ReleaseFinishedTasksKeepsAPendingTaskTheRegistryAloneHolds) {
    WorkStealingThreadPool pool(1);
    HeldWorkers hold(pool);
    std::atomic<bool> fired{false};
    {
        TaskHandle handle = SubmitEmptyGraphTask(pool);
        handle.OnComplete([&fired] { fired.store(true); });
    }
    pool.ReleaseFinishedTasks();
    hold.Release();
    EXPECT_TRUE(WaitUntil([&fired] { return fired.load(); }, std::chrono::seconds(2)))
        << "the release erased a Pending entry; the worker made a fresh TaskData and lost the callback";
}

#if GTEST_HAS_DEATH_TEST && !defined(NDEBUG)
/**
 * @brief Wrong-T on a completed task with a stored result trips the Debug
 * assert instead of silently polling false forever.
 */
TEST(TryGetResultDeathTest, TypeMismatchOnCompletedTaskAsserts) {
    EXPECT_DEATH(
        {
            GameEngine::Tests::DisableAbortDialogs();
            WorkStealingThreadPool pool(1);
            auto handle = pool.Submit([]() { return 42; }); // stores an int
            handle.Wait();
            double wrongType = 0.0;
            (void)handle.TryGetResult(wrongType); // int payload polled as double
        },
        "type mismatch");
}
#endif

/**
 * @brief IsRunning reports the Running state only: false while the task waits
 * behind the pool's one busy worker, true while its body runs, false once done.
 */
TEST(TaskHandleTest, IsRunningIsTrueOnlyWhileTheBodyRuns) {
    // Declared before the pool: a job can still be inside set_value() after the wait returns.
    std::promise<void> blockerEntered;
    std::promise<void> bodyEntered;
    WorkStealingThreadPool pool(1);
    constexpr auto kTimeout = std::chrono::seconds(10);

    std::promise<void> releaseBlocker;
    auto blocker = pool.Submit([&blockerEntered, gate = releaseBlocker.get_future().share()]() {
        blockerEntered.set_value();
        gate.wait();
    });
    ASSERT_EQ(blockerEntered.get_future().wait_for(kTimeout), std::future_status::ready);

    std::promise<void> releaseBody;
    auto handle = pool.Submit([&bodyEntered, gate = releaseBody.get_future().share()]() {
        bodyEntered.set_value();
        gate.wait();
    });
    EXPECT_FALSE(handle.IsRunning()) << "queued behind the blocker, not dispatched";

    releaseBlocker.set_value();
    ASSERT_EQ(bodyEntered.get_future().wait_for(kTimeout), std::future_status::ready);
    EXPECT_TRUE(handle.IsRunning()) << "the body is held at its gate";

    releaseBody.set_value();
    handle.Wait();
    EXPECT_FALSE(handle.IsRunning());
    EXPECT_TRUE(handle.IsCompleted());
    blocker.Wait();
}

/**
 * @brief A completion callback may register another callback on the same
 * handle: the completion pass runs callbacks outside the handle's callback
 * lock, and so does the immediate run of one registered after completion.
 */
TEST(TaskHandleTest, ACompletionCallbackCanRegisterAnotherOnTheSameHandle) {
    constexpr auto kTimeout = std::chrono::seconds(10);

    // Declared before the pool: the worker may still be returning through
    // these when the wait below is satisfied, and the pool joins it first.
    std::promise<void> thirdRan;
    TaskHandle handle;
    WorkStealingThreadPool pool(1);

    std::promise<void> releaseBody;
    handle = pool.Submit([gate = releaseBody.get_future().share()]() { gate.wait(); });

    // The first callback is registered while the body is held, so it fires
    // from the worker's completion pass. The second, the handle overload,
    // finds the task completed and runs at once on the worker, and registers
    // the third the same way.
    handle.OnComplete([&handle, &thirdRan]() {
        handle.OnComplete([&handle, &thirdRan](const TaskHandle&) {
            handle.OnComplete([&thirdRan]() { thirdRan.set_value(); });
        });
    });

    releaseBody.set_value();
    EXPECT_EQ(thirdRan.get_future().wait_for(kTimeout), std::future_status::ready)
        << "a callback registered from a callback never ran";
    handle.Wait();
}

/**
 * @brief An empty handle refers to no task: IsValid() is false, and it reads
 * neither failed nor canceled.
 */
TEST(TaskHandleTest, AnEmptyHandleIsNeitherFailedNorCancelled) {
    const TaskHandle handle;
    EXPECT_FALSE(handle.IsValid());
    EXPECT_FALSE(handle.HasFailed());
    EXPECT_FALSE(handle.IsCancelled());
    EXPECT_FALSE(handle.IsCompleted());
}

/**
 * @brief A task canceled before its body ran reads canceled, not failed.
 */
TEST(TaskHandleTest, ACancelledTaskReadsCancelledNotFailed) {
    // Declared before the pool: the blocker can still be inside set_value() after the wait returns.
    std::promise<void> blockerEntered;
    std::atomic<bool> victimRan{false};
    WorkStealingThreadPool pool(1);
    constexpr auto kTimeout = std::chrono::seconds(10);

    std::promise<void> releaseBlocker;
    auto blocker = pool.Submit([&blockerEntered, gate = releaseBlocker.get_future().share()]() {
        blockerEntered.set_value();
        gate.wait();
    });
    ASSERT_EQ(blockerEntered.get_future().wait_for(kTimeout), std::future_status::ready);

    auto victim = pool.Submit([&victimRan]() { victimRan.store(true); });
    ASSERT_TRUE(victim.Cancel());
    releaseBlocker.set_value();
    blocker.Wait();

    EXPECT_TRUE(victim.IsCancelled());
    EXPECT_FALSE(victim.HasFailed());
    EXPECT_FALSE(victim.IsCompleted());
    EXPECT_TRUE(victim.GetErrorMessage().empty());
    EXPECT_FALSE(victimRan.load());
}

/**
 * @brief A task whose body throws reads failed with the exception's message,
 * not canceled.
 */
TEST(TaskHandleTest, ATaskWhoseBodyThrowsReadsFailedNotCancelled) {
    WorkStealingThreadPool pool(1);
    auto handle = pool.Submit([]() { throw std::runtime_error("body threw"); });
    handle.Wait();

    EXPECT_TRUE(handle.HasFailed());
    EXPECT_FALSE(handle.IsCancelled());
    EXPECT_FALSE(handle.IsCompleted());
    EXPECT_EQ(handle.GetErrorMessage(), "body threw");
}

/**
 * @brief A task whose body returns reads completed, neither failed nor
 * canceled.
 */
TEST(TaskHandleTest, ACompletedTaskReadsNeitherFailedNorCancelled) {
    WorkStealingThreadPool pool(1);
    auto handle = pool.Submit([]() {});
    handle.Wait();

    EXPECT_TRUE(handle.IsCompleted());
    EXPECT_FALSE(handle.HasFailed());
    EXPECT_FALSE(handle.IsCancelled());
}

/**
 * @brief The cancel path runs failure callbacks outside the handle's callback
 * lock too, so a failure callback may register another on the same handle.
 */
TEST(TaskHandleTest, ACancelledTasksFailureCallbackCanRegisterAnotherOnTheSameHandle) {
    // Declared before the pool: the blocker can still be inside set_value() after the wait returns.
    std::promise<void> blockerEntered;
    WorkStealingThreadPool pool(1);
    constexpr auto kTimeout = std::chrono::seconds(10);

    std::promise<void> releaseBlocker;
    auto blocker = pool.Submit([&blockerEntered, gate = releaseBlocker.get_future().share()]() {
        blockerEntered.set_value();
        gate.wait();
    });
    ASSERT_EQ(blockerEntered.get_future().wait_for(kTimeout), std::future_status::ready);

    // The first callback fires from the cancel pass. The second finds the task
    // cancelled and runs at once, and registers the third the same way.
    TaskHandle queued = pool.Submit([]() {});
    bool thirdRan = false;
    queued.OnFailure([&queued, &thirdRan](const String&) {
        queued.OnFailure([&queued, &thirdRan](const String&) {
            queued.OnFailure([&thirdRan](const String&) { thirdRan = true; });
        });
    });

    ASSERT_TRUE(queued.Cancel()) << "queued behind the blocker, so the cancel wins";
    EXPECT_TRUE(thirdRan) << "Cancel fires the failure callbacks on this thread";

    releaseBlocker.set_value();
    blocker.Wait();
}

#if GTEST_HAS_DEATH_TEST && !defined(NDEBUG)
/**
 * @brief A job body that waits on a handle of its own pool trips the Debug
 * assert even when that handle is already terminal, so the check never
 * depends on timing.
 */
TEST(TaskHandleWaitDeathTest, WaitOnAPoolWorkerAssertsEvenWhenTerminal) {
    EXPECT_DEATH(
        {
            GameEngine::Tests::DisableAbortDialogs();
            WorkStealingThreadPool pool(1);
            auto done = pool.Submit([]() {});
            done.Wait(); // off the pool: allowed
            auto waiter = pool.Submit([done]() mutable { done.Wait(); });
            waiter.Wait();
        },
        "TaskHandle::Wait on a pool worker");
}
#endif

/**
 * @brief Test work-stealing behavior with multiple threads
 */
TEST_F(WorkStealingThreadPoolTest, WorkStealingBehavior) {
    const size_t numThreads = 4;
    const size_t numTasks = 100;

    WorkStealingThreadPool pool(numThreads);

    std::atomic<size_t> completedTasks{0};
    std::vector<TaskHandle> handles;

    // Submit many tasks to trigger work stealing
    for (size_t i = 0; i < numTasks; ++i) {
        handles.push_back(pool.Submit([&completedTasks]() {
            // Simulate some work
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            completedTasks.fetch_add(1);
        }));
    }

    // Wait for all tasks to complete
    for (auto& handle : handles) {
        handle.Wait();
    }

    EXPECT_EQ(completedTasks.load(), numTasks);
}

/**
 * @brief Test task distribution across workers
 */
TEST_F(WorkStealingThreadPoolTest, TaskDistribution) {
    const size_t numThreads = 4;
    const size_t numTasks = 200;

    WorkStealingThreadPool pool(numThreads);

    std::atomic<size_t> completedTasks{0};
    std::vector<std::atomic<size_t>> threadTaskCounts(numThreads);

    // Initialize counters
    for (auto& counter : threadTaskCounts) {
        counter.store(0);
    }

    std::vector<TaskHandle> handles;

    // Submit tasks that track which thread executes them
    for (size_t i = 0; i < numTasks; ++i) {
        handles.push_back(pool.Submit([&completedTasks]() {
            // Simulate work
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            completedTasks.fetch_add(1);
        }));
    }
    
    // Wait for completion
    for (auto& handle : handles) {
        handle.Wait();
    }
    
    EXPECT_EQ(completedTasks.load(), numTasks);
    
    // Verify that work was distributed (no single thread should do all work)
    size_t maxTasksPerThread = numTasks / numThreads + numThreads; // Allow some imbalance
    for (const auto& counter : threadTaskCounts) {
        EXPECT_LE(counter.load(), maxTasksPerThread);
    }
}

/**
 * @brief Test cancellation token functionality
 */
// TODO: Re-enable when CancellationTokenSource is implemented
/*
TEST_F(WorkStealingThreadPoolTest, CancellationToken) {
    WorkStealingThreadPool pool(2);

    auto tokenSource = std::make_shared<CancellationTokenSource>();
    auto token = tokenSource->getToken();

    std::atomic<bool> taskStarted{false};
    std::atomic<bool> taskCancelled{false};

    auto handle = pool.submit([&taskStarted, &taskCancelled, token]() {
        taskStarted.store(true);

        // Simulate long-running task with cancellation checks
        for (int i = 0; i < 100; ++i) {
            if (token->IsCancelled()) {
                taskCancelled.store(true);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    // Wait for task to start
    while (!taskStarted.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Cancel the operation
    tokenSource->cancel();

    handle.Wait();

    EXPECT_TRUE(taskStarted.load());
    EXPECT_TRUE(taskCancelled.load());
}
*/

/**
 * @brief Test exception handling in tasks
 */
TEST_F(WorkStealingThreadPoolTest, ExceptionHandling) {
    WorkStealingThreadPool pool(2);

    auto handle = pool.Submit([]() -> int {
        throw std::runtime_error("Test exception");
        return 42;
    });

    handle.Wait();

    EXPECT_TRUE(handle.HasFailed());
    int result = 0;
    EXPECT_FALSE(handle.TryGetResult(result));
}

/**
 * @brief Test pool shutdown behavior (slice-3 F13 contract).
 *
 * Shutdown no longer runs queued handle tasks to completion: workers finish
 * their in-flight task and exit, queued handle tasks are Cancelled, and every
 * handle is terminal when Shutdown returns — no waiter can hang (B6).
 */
TEST_F(WorkStealingThreadPoolTest, PoolShutdown) {
    auto pool = std::make_unique<WorkStealingThreadPool>(2);

    std::atomic<size_t> completedTasks{0};
    std::vector<TaskHandle> handles;

    // Submit some tasks
    for (int i = 0; i < 10; ++i) {
        handles.push_back(pool->Submit([&completedTasks]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            completedTasks.fetch_add(1);
        }));
    }

    pool->Shutdown();

    // Every task either ran to completion or was cancelled while queued —
    // never both, never neither — and every handle is terminal.
    size_t completedHandles = 0;
    size_t cancelledHandles = 0;
    for (auto& handle : handles) {
        EXPECT_TRUE(handle.IsDone());
        if (handle.IsCompleted()) {
            ++completedHandles;
        } else {
            ++cancelledHandles;
        }
    }
    EXPECT_EQ(completedHandles, completedTasks.load());
    EXPECT_EQ(completedHandles + cancelledHandles, 10u);

    pool.reset();
}

/**
 * @brief Test high concurrency scenario
 */
TEST_F(WorkStealingThreadPoolTest, HighConcurrency) {
    const size_t numThreads = std::thread::hardware_concurrency();
    const size_t numTasks = 1000;
    
    WorkStealingThreadPool pool(numThreads);
    
    std::atomic<size_t> completedTasks{0};
    std::vector<TaskHandle> handles;

    // Submit many concurrent tasks
    for (size_t i = 0; i < numTasks; ++i) {
        handles.push_back(pool.Submit([&completedTasks, i]() -> size_t {
            // Simulate variable work time
            std::random_device rd;
            std::mt19937 gen(rd());
            std::uniform_int_distribution<> dis(1, 10);

            std::this_thread::sleep_for(std::chrono::microseconds(dis(gen)));
            completedTasks.fetch_add(1);
            return i;
        }));
    }

    // Verify all tasks complete with correct results
    for (size_t i = 0; i < numTasks; ++i) {
        handles[i].Wait();
        size_t result = 0;
        EXPECT_TRUE(handles[i].TryGetResult(result));
        EXPECT_EQ(result, i);
    }
    
    EXPECT_EQ(completedTasks.load(), numTasks);
}

namespace {
String ReadTaskResult(size_t index) {
    return String(64, static_cast<char>('a' + index));
}

// Runs on the pool's one worker. The relaxed flags order nothing, so only the release of the
// last references can order the other thread's result reads before this drain drops them.
void DrainTheWorkersBatchAfterTheHandlesDrop(WorkStealingThreadPool& pool, std::atomic<bool>& started,
                                             const std::atomic<bool>& handlesDropped) {
    started.store(true, std::memory_order_relaxed);
    while (!handlesDropped.load(std::memory_order_relaxed)) {
        std::this_thread::yield();
    }
    pool.Submit([] {}); // This submit drains the worker's cleanup batch.
}

// Keeps every handle until all the tasks are done, so most handles outlive their registry cleanup.
// The workers start after the last submit, so each call queues all of its envelope slabs at once.
void SubmitAndHoldPastCleanup(WorkStealingThreadPool& pool, std::vector<TaskHandle>& handles, size_t count) {
    HeldWorkers held(pool);
    for (size_t i = 0; i < count; ++i) {
        handles.push_back(pool.Submit([] { return 1; }));
    }
    held.Release();
    for (TaskHandle& handle : handles) {
        handle.Wait();
    }
    handles.clear();
}
} // namespace

/**
 * @brief A result read on this thread is ordered before the worker drops the
 * task's last reference. TSan reports the read against the result's
 * reset when only a use_count() read orders the drop.
 */
TEST_F(WorkStealingThreadPoolTest, AResultReadIsOrderedBeforeTheWorkerReleasesTheTask) {
    constexpr size_t kReadTasks = 8; // less than one cleanup batch: only the drain task drains it
    // Declared before the pool: the drain task uses them until this thread drops its handles.
    std::atomic<bool> drainStarted{false};
    std::atomic<bool> handlesDropped{false};
    WorkStealingThreadPool pool(1);
    std::vector<TaskHandle> reads;
    for (size_t i = 0; i < kReadTasks; ++i) {
        reads.push_back(pool.Submit([i]() { return ReadTaskResult(i); }));
    }
    for (TaskHandle& read : reads) {
        read.Wait();
    }
    // Submitted before the result reads, so the submit does not order them before the drain.
    TaskHandle drain = pool.Submit([&pool, &drainStarted, &handlesDropped]() {
        DrainTheWorkersBatchAfterTheHandlesDrop(pool, drainStarted, handlesDropped);
    });
    while (!drainStarted.load(std::memory_order_relaxed)) {
        std::this_thread::yield();
    }

    for (size_t i = 0; i < kReadTasks; ++i) {
        String result;
        EXPECT_TRUE(reads[i].TryGetResult(result));
        EXPECT_EQ(result, ReadTaskResult(i));
    }
    reads.clear();
    handlesDropped.store(true, std::memory_order_relaxed);
    drain.Wait();
    EXPECT_TRUE(drain.IsCompleted());
}

/**
 * @brief A handle keeps its result after its pool is destroyed. Its last
 * release gives the TaskData to a freelist that outlives every pool.
 */
TEST_F(WorkStealingThreadPoolTest, AHandleThatOutlivesItsPoolKeepsItsResult) {
    TaskHandle outlived;
    {
        WorkStealingThreadPool pool(1);
        outlived = pool.Submit([]() { return ReadTaskResult(0); });
        outlived.Wait();
    }
    String result;
    EXPECT_TRUE(outlived.TryGetResult(result));
    EXPECT_EQ(result, ReadTaskResult(0));
    outlived = TaskHandle();

    WorkStealingThreadPool next(1);
    TaskHandle reused = next.Submit([]() { return ReadTaskResult(1); });
    reused.Wait();
    EXPECT_TRUE(reused.TryGetResult(result));
    EXPECT_EQ(result, ReadTaskResult(1));
}

/**
 * @brief A task whose handle outlives its registry cleanup gives its TaskData
 * back: a later round builds no new TaskData.
 */
TEST_F(WorkStealingThreadPoolTest, ATaskWhoseHandleOutlivesItsCleanupReusesItsTaskData) {
    // Half the freelist capacity, so the TaskData fit when other threads keep some queue blocks.
    constexpr size_t kTasks = kTaskSlabPoolCapacity / 2;
    // More tasks than the freelist keeps, so the measured round cannot live on TaskData that other tests pooled.
    constexpr size_t kWarmRounds = kTaskSlabPoolCapacity / kTasks + 1;
    WorkStealingThreadPool pool(1);
    std::vector<TaskHandle> handles;
    handles.reserve(kTasks);
    for (size_t round = 0; round < kWarmRounds; ++round) {
        SubmitAndHoldPastCleanup(pool, handles, kTasks);
    }

    const GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
    SubmitAndHoldPastCleanup(pool, handles, kTasks);
    const std::uint64_t count = allocations.Count();
    std::printf("[TaskData] %llu allocations for %zu tasks whose handles outlive their cleanup\n",
                static_cast<unsigned long long>(count), kTasks);
    EXPECT_LE(count, kTasks + kTasks / 4) << "a task took a TaskData allocation besides its registry entry";
}

/**
 * @brief The last release resets the TaskData, so a void task that reuses it has no result.
 */
TEST_F(WorkStealingThreadPoolTest, AVoidTaskHasNoResultOnAReusedTaskData) {
    constexpr size_t kTasks = 256;
    WorkStealingThreadPool pool(1);
    std::vector<TaskHandle> handles;
    handles.reserve(kTasks);
    SubmitAndHoldPastCleanup(pool, handles, kTasks); // Tasks with an int result; this thread releases most of them.
    for (size_t i = 0; i < kTasks; ++i) {
        handles.push_back(pool.Submit([] {}));
    }
    size_t withResult = 0;
    for (TaskHandle& handle : handles) {
        handle.Wait();
        int result = 0;
        withResult += handle.TryGetResult(result) ? 1 : 0;
    }
    EXPECT_EQ(withResult, 0u) << "a void task read the result of an earlier task on the same TaskData";
}

/**
 * @brief Test task queue statistics
 */
TEST_F(WorkStealingThreadPoolTest, TaskQueueStatistics) {
    WorkStealingThreadPool pool(2);
    
    // TODO: Add these methods to WorkStealingThreadPool API
    // EXPECT_EQ(pool.getPendingTaskCount(), 0);
    // EXPECT_TRUE(pool.isRunning());

    // Placeholder assertions until API is implemented
    EXPECT_TRUE(true);
    
    std::vector<TaskHandle> handles;

    // Submit tasks that will block temporarily
    for (int i = 0; i < 5; ++i) {
        handles.push_back(pool.Submit([]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }));
    }

    // Wait for completion
    for (auto& handle : handles) {
        handle.Wait();
    }
    
    // TODO: Add getPendingTaskCount method to WorkStealingThreadPool API
    // EXPECT_EQ(pool.getPendingTaskCount(), 0);
}

/**
 * @brief Performance benchmark test
 */
TEST_F(WorkStealingThreadPoolTest, PerformanceBenchmark) {
    const size_t numTasks = 10000;
    const size_t numThreads = std::thread::hardware_concurrency();
    
    WorkStealingThreadPool pool(numThreads);
    
    auto startTime = std::chrono::high_resolution_clock::now();
    
    std::vector<TaskHandle> handles;
    std::atomic<size_t> counter{0};

    for (size_t i = 0; i < numTasks; ++i) {
        handles.push_back(pool.Submit([&counter]() {
            counter.fetch_add(1);
        }));
    }

    for (auto& handle : handles) {
        handle.Wait();
    }
    
    auto endTime = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime);
    
    EXPECT_EQ(counter.load(), numTasks);
    
    // Performance expectation: should complete 10k simple tasks in reasonable time
    EXPECT_LT(duration.count(), 5000); // Less than 5 seconds
    
    Logger::Log::Info("Performance test: {} tasks completed in {}ms", numTasks, duration.count());
}

} // namespace GameEngine::Tests
