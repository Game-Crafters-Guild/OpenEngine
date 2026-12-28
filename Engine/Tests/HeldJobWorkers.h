#pragma once

#include "Core/Engine.h"
#include "ImportGate.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/Types.h"

#include <gtest/gtest.h>

#include <memory>

namespace GameEngine::Testing
{

// Occupies every worker of the engine's pool until Release, so a task submitted meanwhile stays queued.
class WorkerHold
{
  public:
    WorkerHold()
    {
        JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
        m_Workers = static_cast<int>(pool.GetWorkerCount());
        for (int worker = 0; worker < m_Workers; ++worker)
            pool.EnqueueWork([gate = m_Gate] { gate->Hold(); });
    }
    ~WorkerHold() { Release(); }
    WorkerHold(const WorkerHold&) = delete;
    WorkerHold& operator=(const WorkerHold&) = delete;

    testing::AssertionResult AllHeld() const { return m_Gate->WaitForEntered(m_Workers); }
    void Release() { m_Gate->Release(); }

  private:
    std::shared_ptr<ImportGate> m_Gate = std::make_shared<ImportGate>();
    int m_Workers = 0;
};

// The count of jobs queued on each lane of the engine's pool. While every worker is held, a job stays in
// the queue of its lane.
struct LaneQueues
{
    uint32 Normal = 0;
    uint32 Awaited = 0;
    uint32 Background = 0;

    static LaneQueues Now()
    {
        const JobSystem::JobSystemStatistics stats = EngineCore::GetInstance().GetJobSystem().GetStatistics();
        return {stats.Normal.Queued, stats.Awaited.Queued, stats.Background.Queued};
    }
};

} // namespace GameEngine::Testing
