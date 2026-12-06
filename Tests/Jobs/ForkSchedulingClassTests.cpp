// A worker runs a fork that a thread joins (a Run, a ParallelFor helper) at least at that thread's scheduling
// class and gets its own class back after it. A test thread with an explicit class stands in for the frame
// thread. macOS only: the other platforms have no scheduling class in the platform layer.

#include "JobSystem/WorkStealingThreadPool.h"
#include "Platform/Thread.h"

#include <gtest/gtest.h>

#if defined(__APPLE__)

#include <pthread/qos.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

using namespace JobSystem;

namespace GameEngine::Tests
{

namespace
{

constexpr size_t kWorkers = 8;
constexpr size_t kForks = 4 * kWorkers;
// Each body sleeps, so that the joining thread cannot run every body itself.
constexpr auto kBodySleep = std::chrono::microseconds(200);

// What the bodies of one join read: how many ran on a worker and on the joining thread, and how many of
// each ran at the class asked of them.
struct ClassReadings
{
    std::atomic<uint32_t> WorkerBodies{0};
    std::atomic<uint32_t> WorkerAtClass{0};
    std::atomic<uint32_t> CallerBodies{0};
    std::atomic<uint32_t> CallerAtClass{0};

    void Record(const WorkStealingThreadPool& pool, qos_class_t workerClass, qos_class_t callerClass)
    {
        const qos_class_t current = qos_class_self();
        if (pool.GetCurrentWorkerId() < kWorkers)
        {
            WorkerBodies.fetch_add(1);
            WorkerAtClass.fetch_add(current == workerClass ? 1 : 0);
            return;
        }
        CallerBodies.fetch_add(1);
        CallerAtClass.fetch_add(current == callerClass ? 1 : 0);
    }
};

// Runs `fn` on a new thread at `threadClass` and joins it.
template <typename F>
void RunOnThreadAtClass(qos_class_t threadClass, F&& fn)
{
    std::thread thread([&] {
        ASSERT_EQ(pthread_set_qos_class_self_np(threadClass, 0), 0);
        fn();
    });
    thread.join();
}

// Forks kForks sleeping bodies from the calling thread and joins them; workers must read `workerClass`.
void ForkAndJoin(WorkStealingThreadPool& pool, ClassReadings& readings, qos_class_t workerClass)
{
    const qos_class_t callerClass = qos_class_self();
    JobCounter counter;
    for (size_t i = 0; i < kForks; ++i)
    {
        pool.Run([&pool, &readings, workerClass, callerClass] {
            std::this_thread::sleep_for(kBodySleep);
            readings.Record(pool, workerClass, callerClass);
        }, counter);
    }
    pool.Wait(counter);
}

// The workers' own class: what a worker reads in a body that a thread at UTILITY, below every worker,
// forks. Fails when the workers disagree or when their class leaves no room above it.
qos_class_t ReadWorkersOwnClass(WorkStealingThreadPool& pool)
{
    std::atomic<int> seen{-1};
    std::atomic<bool> agree{true};
    RunOnThreadAtClass(QOS_CLASS_UTILITY, [&] {
        JobCounter counter;
        for (size_t i = 0; i < kForks; ++i)
        {
            pool.Run([&pool, &seen, &agree] {
                std::this_thread::sleep_for(kBodySleep);
                if (pool.GetCurrentWorkerId() >= kWorkers)
                    return;
                int expected = -1;
                const int current = static_cast<int>(qos_class_self());
                if (!seen.compare_exchange_strong(expected, current) && expected != current)
                    agree.store(false);
            }, counter);
        }
        pool.Wait(counter);
    });
    EXPECT_TRUE(agree.load()) << "workers read different classes";
    return static_cast<qos_class_t>(seen.load());
}

// Holds the test until the workers' own class is known and lies strictly between UTILITY and
// USER_INTERACTIVE, so that a raise and a lowering can both be seen.
void ExpectWorkersBetweenUtilityAndInteractive(qos_class_t workersClass)
{
    EXPECT_GT(static_cast<int>(workersClass), static_cast<int>(QOS_CLASS_UTILITY));
    EXPECT_LT(static_cast<int>(workersClass), static_cast<int>(QOS_CLASS_USER_INTERACTIVE));
}

} // namespace

TEST(ForkSchedulingClass, RunJoinedAtInteractiveRunsOnWorkersAtThatClassAndWorkersGetTheirOwnBack)
{
    WorkStealingThreadPool pool(kWorkers);
    const qos_class_t workersClass = ReadWorkersOwnClass(pool);
    ExpectWorkersBetweenUtilityAndInteractive(workersClass);

    ClassReadings readings;
    qos_class_t callerAfter = QOS_CLASS_UNSPECIFIED;
    RunOnThreadAtClass(QOS_CLASS_USER_INTERACTIVE, [&] {
        ForkAndJoin(pool, readings, QOS_CLASS_USER_INTERACTIVE);
        callerAfter = qos_class_self();
    });

    ASSERT_GT(readings.WorkerBodies.load(), 0u);
    EXPECT_EQ(readings.WorkerAtClass.load(), readings.WorkerBodies.load());
    EXPECT_EQ(readings.CallerAtClass.load(), readings.CallerBodies.load());
    EXPECT_EQ(callerAfter, QOS_CLASS_USER_INTERACTIVE);
    EXPECT_EQ(ReadWorkersOwnClass(pool), workersClass);
}

TEST(ForkSchedulingClass, WorkThatNoHigherClassThreadJoinsKeepsTheWorkersOwnClass)
{
    WorkStealingThreadPool pool(kWorkers);
    const qos_class_t workersClass = ReadWorkersOwnClass(pool);
    ExpectWorkersBetweenUtilityAndInteractive(workersClass);

    // A fork joined by a thread below the workers' class: the workers are not lowered.
    ClassReadings belowWorkers;
    RunOnThreadAtClass(QOS_CLASS_UTILITY, [&] { ForkAndJoin(pool, belowWorkers, workersClass); });
    // Queued jobs from a thread at USER_INTERACTIVE: nobody joins them as a fork.
    ClassReadings queued;
    RunOnThreadAtClass(QOS_CLASS_USER_INTERACTIVE, [&] {
        std::vector<TaskHandle> handles;
        for (size_t i = 0; i < kForks; ++i)
        {
            handles.push_back(pool.Submit([&pool, &queued, workersClass] {
                std::this_thread::sleep_for(kBodySleep);
                queued.Record(pool, workersClass, QOS_CLASS_UNSPECIFIED);
            }));
        }
        for (TaskHandle& handle : handles)
            handle.Wait();
    });

    ASSERT_GT(belowWorkers.WorkerBodies.load(), 0u);
    EXPECT_EQ(belowWorkers.WorkerAtClass.load(), belowWorkers.WorkerBodies.load());
    ASSERT_GT(queued.WorkerBodies.load(), 0u);
    EXPECT_EQ(queued.WorkerAtClass.load(), queued.WorkerBodies.load());
}

TEST(ForkSchedulingClass, NestedJoinOnAWorkerKeepsTheClassUntilTheOuterBodyEnds)
{
    WorkStealingThreadPool pool(kWorkers);
    const qos_class_t workersClass = ReadWorkersOwnClass(pool);
    ExpectWorkersBetweenUtilityAndInteractive(workersClass);

    std::atomic<uint32_t> outerOnWorker{0};
    std::atomic<uint32_t> outerAtClassAfterNestedJoin{0};
    ClassReadings inner;
    RunOnThreadAtClass(QOS_CLASS_USER_INTERACTIVE, [&] {
        JobCounter outer;
        for (size_t i = 0; i < kWorkers; ++i)
        {
            pool.Run([&] {
                std::this_thread::sleep_for(kBodySleep);
                if (pool.GetCurrentWorkerId() >= kWorkers)
                    return;
                ForkAndJoin(pool, inner, QOS_CLASS_USER_INTERACTIVE);
                outerOnWorker.fetch_add(1);
                outerAtClassAfterNestedJoin.fetch_add(qos_class_self() == QOS_CLASS_USER_INTERACTIVE ? 1 : 0);
            }, outer);
        }
        pool.Wait(outer);
    });

    ASSERT_GT(outerOnWorker.load(), 0u);
    EXPECT_EQ(outerAtClassAfterNestedJoin.load(), outerOnWorker.load());
    EXPECT_EQ(inner.WorkerAtClass.load(), inner.WorkerBodies.load());
    EXPECT_EQ(ReadWorkersOwnClass(pool), workersClass);
}

TEST(ForkSchedulingClass, ParallelForHelpersRunAtTheCallersClassAndGiveItBack)
{
    WorkStealingThreadPool pool(kWorkers);
    const qos_class_t workersClass = ReadWorkersOwnClass(pool);
    ExpectWorkersBetweenUtilityAndInteractive(workersClass);

    ClassReadings readings;
    RunOnThreadAtClass(QOS_CLASS_USER_INTERACTIVE, [&] {
        ParallelFor(&pool, kForks, [&](size_t) {
            std::this_thread::sleep_for(kBodySleep);
            readings.Record(pool, QOS_CLASS_USER_INTERACTIVE, QOS_CLASS_USER_INTERACTIVE);
        });
    });

    ASSERT_GT(readings.WorkerBodies.load(), 0u);
    EXPECT_EQ(readings.WorkerAtClass.load(), readings.WorkerBodies.load());
    EXPECT_EQ(readings.CallerAtClass.load(), readings.CallerBodies.load());
    EXPECT_EQ(ReadWorkersOwnClass(pool), workersClass);
}

// A helper with an admission hook runs one unit and publishes a copy of itself: each of those runs gives
// the worker its own class back.
TEST(ForkSchedulingClass, AdmittedParallelForHelpersRunAtTheCallersClassAndGiveItBack)
{
    WorkStealingThreadPool pool(kWorkers);
    const qos_class_t workersClass = ReadWorkersOwnClass(pool);
    ExpectWorkersBetweenUtilityAndInteractive(workersClass);

    ParallelForOptions::UnitAdmission admission{[] { return true; }, [] {}};
    ParallelForOptions options;
    options.Admission = &admission;
    ClassReadings readings;
    RunOnThreadAtClass(QOS_CLASS_USER_INTERACTIVE, [&] {
        ParallelFor(&pool, kForks, [&](size_t) {
            std::this_thread::sleep_for(kBodySleep);
            readings.Record(pool, QOS_CLASS_USER_INTERACTIVE, QOS_CLASS_USER_INTERACTIVE);
        }, options);
    });

    ASSERT_GT(readings.WorkerBodies.load(), 0u);
    EXPECT_EQ(readings.WorkerAtClass.load(), readings.WorkerBodies.load());
    EXPECT_EQ(ReadWorkersOwnClass(pool), workersClass);
}

#if GE_DEBUG_INSTRUMENTATION
// One worker runs all eight forks of a join in one visit: the first body holds the visit until the joining
// thread has queued the other seven, and the joining thread waits for all eight before its Wait, so it runs
// none. The class changes exactly twice for the whole run (raise, then restore), not twice per body.
TEST(ForkSchedulingClass, OneVisitThatRunsEightForksChangesTheWorkersClassExactlyTwice)
{
    constexpr uint32_t kBodies = 8;
    std::atomic<bool> allQueued{false};
    std::atomic<uint32_t> bodiesDone{0};
    std::atomic<uint32_t> workerBodies{0};
    uint64_t changesBefore = 0;
    {
        WorkStealingThreadPool pool(1);
        // A queued job, not a fork: no joining thread can take it from the worker, and it changes no class.
        std::atomic<int> workerClass{-1};
        pool.EnqueueWork([&workerClass] { workerClass.store(static_cast<int>(qos_class_self())); });
        while (workerClass.load() < 0)
            std::this_thread::yield();
        ExpectWorkersBetweenUtilityAndInteractive(static_cast<qos_class_t>(workerClass.load()));
        changesBefore = WorkStealingThreadPool::GetForkSchedulingClassChangesForTests();
        RunOnThreadAtClass(QOS_CLASS_USER_INTERACTIVE, [&] {
            JobCounter counter;
            for (uint32_t body = 0; body < kBodies; ++body)
            {
                pool.Run([&pool, &allQueued, &bodiesDone, &workerBodies, body] {
                    while (body == 0 && !allQueued.load(std::memory_order_acquire))
                        std::this_thread::yield();
                    if (pool.GetCurrentWorkerId() == 0)
                        workerBodies.fetch_add(1);
                    bodiesDone.fetch_add(1, std::memory_order_release);
                }, counter);
            }
            allQueued.store(true, std::memory_order_release);
            while (bodiesDone.load(std::memory_order_acquire) < kBodies)
                std::this_thread::yield();
            pool.Wait(counter);
        });
    } // The pool's destructor joins the worker, so the visit's restore is counted.
    const uint64_t changes = WorkStealingThreadPool::GetForkSchedulingClassChangesForTests() - changesBefore;

    constexpr int kReads = 1000000;
    const auto readStart = std::chrono::steady_clock::now();
    int classSum = 0;
    for (int i = 0; i < kReads; ++i)
        classSum += GameEngine::Platform::GetCurrentThreadSchedulingClass();
    const double readNs =
        std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - readStart).count() / kReads;

    std::printf("[ count ] one join of %u forks, %u on the worker: %llu class changes (a change per body would "
                "be %u); class read %.2f ns (sum %d)\n",
                kBodies, workerBodies.load(), static_cast<unsigned long long>(changes), 2 * workerBodies.load(),
                readNs, classSum);
    ASSERT_EQ(workerBodies.load(), kBodies);
    EXPECT_EQ(changes, 2u);
}
#endif

} // namespace GameEngine::Tests

#endif
