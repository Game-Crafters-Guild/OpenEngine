#include "TerrainSurface/TerrainRuleRowWeights/TerrainRuleRowWeightsByThread.h"

#include "JobSystem/WorkStealingThreadPool.h"

#include <cassert>

namespace GameEngine::TerrainECS
{

RuleRowWeightsByThread::RuleRowWeightsByThread(const JobSystem::WorkStealingThreadPool* pool)
    : m_Pool(pool)
    , m_Slots((pool ? pool->GetWorkerCount() : 0u) + 1u)
    , m_Owner(std::this_thread::get_id())
{
}

RuleRowWeights& RuleRowWeightsByThread::OfThisThread()
{
    if (JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(m_Pool))
    {
        const std::size_t worker = m_Pool->GetCurrentWorkerId();
        assert(worker + 1u < m_Slots.size() && "a worker id outside the bake's pool");
        return m_Slots[worker];
    }
    assert(std::this_thread::get_id() == m_Owner && "an off-pool thread that did not make the scratch ran a band");
    return m_Slots.back();
}

} // namespace GameEngine::TerrainECS
