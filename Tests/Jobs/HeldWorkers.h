#pragma once

#include "../HangGuard.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <limits>
#include <thread>
#include <utility>

namespace GameEngine::Tests
{

// Nanoseconds on the steady clock.
inline int64_t SteadyNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Holds `workers` workers of the pool (every worker by default) inside one
// task each until Release(), which returns once every holding task has stopped
// touching this object, so it may be destroyed before the pool. A pool that
// shuts down lets its held workers go, since its shutdown joins them; they
// then take no more work. Destroying it releases the workers it still holds,
// so a test that returns early on a failed assertion does not leave the pool
// held.
class HeldWorkers
{
  public:
    static constexpr size_t kEveryWorker = std::numeric_limits<size_t>::max();

    explicit HeldWorkers(JobSystem::WorkStealingThreadPool& pool, size_t workers = kEveryWorker)
    {
        if (workers == kEveryWorker)
            workers = pool.GetWorkerCount();
        for (size_t i = 0; i < workers; ++i)
        {
            pool.EnqueueWork([this, &pool] {
                m_Holding.fetch_add(1);
                while (!m_Released.load() && !pool.IsShuttingDown())
                    std::this_thread::yield();
                m_Holding.fetch_sub(1);
            });
        }
        EXPECT_TRUE(HoldsBeforeHangGuard([this, workers] { return m_Holding.load() == workers; }));
    }
    ~HeldWorkers() { Release(); }

    HeldWorkers(const HeldWorkers&) = delete;
    HeldWorkers& operator=(const HeldWorkers&) = delete;

    void Release()
    {
        m_Released.store(true);
        EXPECT_TRUE(HoldsBeforeHangGuard([this] { return m_Holding.load() == 0; }));
    }

  private:
    std::atomic<size_t> m_Holding{0};
    std::atomic<bool> m_Released{false};
};

// Runs `work` on this thread while every worker of the pool is held. At the hang guard the workers go, so that a
// `work` that waits for one of them ends: the result is then a failure.
template <typename Work>
testing::AssertionResult EndsWithEveryWorkerHeld(JobSystem::WorkStealingThreadPool& pool, Work&& work)
{
    HeldWorkers workers(pool);
    std::atomic<bool> released{false};
    std::promise<void> ended;
    std::thread guard([&workers, &released, end = ended.get_future()] {
        if (end.wait_for(kHangGuard) == std::future_status::ready)
            return;
        released.store(true);
        workers.Release();
    });
    std::forward<Work>(work)();
    ended.set_value();
    guard.join();
    return released.load() ? testing::AssertionFailure() << "the work waited for a worker" : testing::AssertionSuccess();
}

#if GE_DEBUG_INSTRUMENTATION
// Installs a wake hook for one scope. On exit it calls `onExit` (when set), then
// removes the hook.
class ScopedWakeHook
{
  public:
    using Hook = void (*)(JobSystem::WorkStealingThreadPool::WakePoint point, size_t workerId);

    explicit ScopedWakeHook(Hook hook, void (*onExit)() = nullptr) : m_OnExit(onExit)
    {
        JobSystem::WorkStealingThreadPool::SetWakeHookForTests(hook);
    }
    ~ScopedWakeHook()
    {
        if (m_OnExit)
            m_OnExit();
        JobSystem::WorkStealingThreadPool::SetWakeHookForTests(nullptr);
    }

    ScopedWakeHook(const ScopedWakeHook&) = delete;
    ScopedWakeHook& operator=(const ScopedWakeHook&) = delete;

  private:
    void (*m_OnExit)();
};
#endif

} // namespace GameEngine::Tests
