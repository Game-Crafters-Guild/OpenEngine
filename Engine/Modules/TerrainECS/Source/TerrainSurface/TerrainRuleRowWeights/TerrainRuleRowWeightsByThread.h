#pragma once

#include "TerrainSurface/TerrainRuleRowWeights/TerrainRuleRowWeights.h"

#include <thread>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::TerrainECS
{

/// One RuleRowWeights scratch for each thread that runs row bands of one splat bake. A worker of the bake's pool
/// takes the slot of its id; another thread takes the last slot, which only the thread that made this object may
/// use. A band does not wait on the pool, so a thread runs one band at a time. The scratch lives for one bake.
class RuleRowWeightsByThread
{
  public:
    /// `pool` is the pool that runs the bake's bands, or null when the calling thread runs them all.
    explicit RuleRowWeightsByThread(const JobSystem::WorkStealingThreadPool* pool);

    /// The scratch of the calling thread.
    RuleRowWeights& OfThisThread();

  private:
    const JobSystem::WorkStealingThreadPool* m_Pool = nullptr;
    std::vector<RuleRowWeights> m_Slots;
    std::thread::id m_Owner;
};

} // namespace GameEngine::TerrainECS
