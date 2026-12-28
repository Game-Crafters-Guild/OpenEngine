#pragma once

#include "JobSystem/Types.h"

namespace JobSystem::Detail
{

/**
 * @brief Make the calling thread's producer in the freelist, so that its
 * releases allocate nothing. A pool thread calls it when it starts; a growth
 * of the freelist's producer table also falls here. Adds no slab.
 */
void MakeTaskSlabProducerForThisThread();

/**
 * @brief Add `count` fresh heap slabs to the freelist, up to its retention
 * cap. A pool provisions the slabs its ParallelFor helpers can hold at once,
 * so its forks take no heap allocation once it exists.
 */
void ProvisionTaskSlabs(size_t count);

} // namespace JobSystem::Detail
