#pragma once

#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <atomic>
#include <thread>

namespace GameEngine::TestUtils
{

// Holds the only worker of a one-worker pool until Release or its end, so that a job queued behind it stays in flight.
class WorkerBlocker
{
public:
    explicit WorkerBlocker(JobSystem::WorkStealingThreadPool& pool) : m_Pool(pool)
    {
        m_Pool.Run([this] { HoldTheWorker(); }, m_Counter);
        while (!m_Started.load(std::memory_order_acquire))
            std::this_thread::yield();
    }
    ~WorkerBlocker() { Release(); }
    WorkerBlocker(const WorkerBlocker&) = delete;
    WorkerBlocker& operator=(const WorkerBlocker&) = delete;

    void Release()
    {
        m_Released.store(true, std::memory_order_release);
        m_Pool.Wait(m_Counter);
    }

private:
    void HoldTheWorker()
    {
        m_Started.store(true, std::memory_order_release);
        while (!m_Released.load(std::memory_order_acquire))
            std::this_thread::yield();
    }

    JobSystem::WorkStealingThreadPool& m_Pool;
    JobSystem::JobCounter m_Counter;
    std::atomic<bool> m_Started{false};
    std::atomic<bool> m_Released{false};
};

} // namespace GameEngine::TestUtils
