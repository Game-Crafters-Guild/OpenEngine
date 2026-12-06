/**
 * @file IndirectSlotStats.cpp
 * @brief The per-pass indirect-count command slot tally of one app frame.
 */

#include "Rendering/Core/IndirectSlotStats.h"

#include <utility>

namespace GameEngine
{
namespace Rendering
{

void IndirectSlotStats::StartCounting()
{
    m_FramesAsked.store(kFramesPerAsk, std::memory_order_relaxed);
}

bool IndirectSlotStats::IsCounting() const
{
    return m_Counting.load(std::memory_order_relaxed);
}

void IndirectSlotStats::Add(const Pass& pass)
{
    std::lock_guard lock(m_Mutex);
    m_Recording.passes.push_back(pass);
    m_Recording.draws += pass.draws;
    m_Recording.reservedSlots += pass.reservedSlots;
}

void IndirectSlotStats::EndFrame()
{
    // No open ask: the tally is off and no pass added a row. A frame nobody asked for stops here.
    if (m_FramesAsked.load(std::memory_order_relaxed) == 0u)
        return;
    // Only this function lowers the count, so it does not go below zero. A new ask sets it again.
    const bool keepCounting = m_FramesAsked.fetch_sub(1u, std::memory_order_relaxed) > 1u;
    if (m_Counting.load(std::memory_order_relaxed))
    {
        // The swap keeps both vectors' storage, so steady frames allocate nothing. At the stop the
        // reading empties, so a reply after the stop never shows a frame counted before it.
        std::lock_guard lock(m_Mutex);
        if (keepCounting)
            std::swap(m_Reading, m_Recording);
        else
            m_Reading = Frame{};
        m_Recording.passes.clear();
        m_Recording.draws         = 0;
        m_Recording.reservedSlots = 0;
    }
    m_Counting.store(keepCounting, std::memory_order_relaxed);
}

IndirectSlotStats::Frame IndirectSlotStats::Read() const
{
    std::lock_guard lock(m_Mutex);
    return m_Reading;
}

} // namespace Rendering
} // namespace GameEngine
