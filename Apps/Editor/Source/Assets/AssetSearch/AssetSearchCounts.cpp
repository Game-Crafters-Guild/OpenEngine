#include "AssetSearchCounts.h"

namespace GameEngine
{

uint64_t AssetSearchCounts::Restart()
{
    std::lock_guard lock(m_Mutex);
    m_Counts = {};
    const uint64_t generation = m_Generation.load(std::memory_order_relaxed) + 1;
    m_Generation.store(generation, std::memory_order_release);
    return generation;
}

bool AssetSearchCounts::IsCurrent(uint64_t generation) const
{
    return generation == m_Generation.load(std::memory_order_acquire);
}

bool AssetSearchCounts::Add(uint64_t generation, const Counts& counts)
{
    std::lock_guard lock(m_Mutex);
    if (generation != m_Generation.load(std::memory_order_relaxed))
        return false;
    m_Counts.Listed += counts.Listed;
    m_Counts.HiddenMatches += counts.HiddenMatches;
    return true;
}

AssetSearchCounts::Counts AssetSearchCounts::Read()
{
    std::lock_guard lock(m_Mutex);
    return m_Counts;
}

} // namespace GameEngine
