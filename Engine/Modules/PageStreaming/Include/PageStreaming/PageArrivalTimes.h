#pragma once

#include "Types/Types.h"

#include <array>

namespace GameEngine::PageStreaming
{

/// How long one page took to arrive in its pool: from the first frame its stream wanted it while it had no slot, to the
/// frame the pool gave it one. Frames count the frames that drew its parent in its place; microseconds are the time
/// between those two frames, the same at any frame rate.
struct PageArrival
{
    uint32 Frames = 0;
    uint32 Microseconds = 0;
};

/// The arrivals in a pool's window. Each statistic is taken on the frames and on the microseconds separately.
struct PageArrivalSummary
{
    uint32 Pages = 0;         ///< arrivals in the window
    PageArrival Median;       ///< the nearest-rank median
    PageArrival Percentile95; ///< the nearest-rank 95th percentile
    PageArrival Worst;
};

/// A pool's wanted pages that have no slot now: how many, and how long the oldest of them has waited so far.
struct PageOpenWaits
{
    uint32 Pages = 0;
    PageArrival Oldest; ///< from the start of the oldest wait to the last Update
};

/// A page pool's latest arrivals (the window) and its arrivals since the pool started. Adding one allocates nothing.
class PageArrivalTimes
{
public:
    /// The arrivals the window keeps: a camera move places tens to a few hundred pages.
    static constexpr uint32 kWindow = 256;

    void Add(PageArrival arrival);
    /// The arrivals since the pool started.
    uint64 Total() const { return m_Total; }
    /// The median, the 95th percentile and the worst of the window, from a copy on the stack.
    PageArrivalSummary Summary() const;
    /// Adds `pages` waits that ended with no slot: their stream stopped wanting the page.
    void AddDropped(uint32 pages) { m_Dropped += pages; }
    /// The waits that ended with no slot since the pool started. The waits of a stream that is removed or restarted
    /// end with the stream and are not counted: the page did not stop being wanted.
    uint64 Dropped() const { return m_Dropped; }

private:
    std::array<PageArrival, kWindow> m_Window{};
    uint64 m_Total = 0; // the next arrival goes to m_Window[m_Total % kWindow]
    uint64 m_Dropped = 0;
};

} // namespace GameEngine::PageStreaming
