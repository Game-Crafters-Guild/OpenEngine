#pragma once

#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/Types.h"

#include <algorithm>
#include <numeric>
#include <span>

namespace GameEngine::Particles
{
// The helpers that `work` is worth: one worker of `pool` for each `workPerHelper` of it, at most all of them. None
// without a pool.
inline size_t HelpersFor(const JobSystem::WorkStealingThreadPool* pool, uint64 work, uint64 workPerHelper)
{
    return pool ? std::min<size_t>(work / workPerHelper, pool->GetWorkerCount()) : 0;
}

// Fills `order` with the units [0, order.size()), the ones with the most work first, so the last ones to finish are
// small. `workOf(unit)` is the work of a unit.
template <typename WorkOf>
void OrderByFallingWork(std::span<uint32> order, const WorkOf& workOf)
{
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [&workOf](uint32 a, uint32 b) { return workOf(a) > workOf(b); });
}
} // namespace GameEngine::Particles
