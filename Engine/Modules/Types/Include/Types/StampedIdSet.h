#pragma once

#include "Types/Types.h"

#include <algorithm>
#include <cstddef>
#include <vector>

namespace GameEngine
{

/// A set of dense ids (small integers that their owner reuses) whose Clear takes constant time.
/// Each id has an entry that holds the stamp of its last Insert. Clear steps the stamp, so it ends every Insert at once.
/// The entries grow to the highest id inserted and stay, so a warm set asks for no memory.
class StampedIdSet
{
  public:
    /// Ends every Insert so far. Writes no entry, except once in 2^32 - 1 calls, when the stamp wraps.
    void Clear() noexcept
    {
        if (++m_Stamp == 0)
        {
            // After the stamp wraps, an old entry could equal it: drop them all once.
            std::fill(m_Stamps.begin(), m_Stamps.end(), 0u);
            m_Stamp = 1;
        }
    }

    /// Adds `id`. The first Insert of a new highest id grows the entries to it.
    void Insert(uint32 id)
    {
        if (id >= m_Stamps.size())
            m_Stamps.resize(static_cast<std::size_t>(id) + 1, 0u);
        m_Stamps[id] = m_Stamp;
    }

    /// True when `id` was inserted after the last Clear.
    bool Contains(uint32 id) const noexcept { return id < m_Stamps.size() && m_Stamps[id] == m_Stamp; }

  private:
    std::vector<uint32> m_Stamps;
    uint32 m_Stamp = 1;
};

} // namespace GameEngine
