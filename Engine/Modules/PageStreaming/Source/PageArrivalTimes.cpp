#include "PageStreaming/PageArrivalTimes.h"

#include <algorithm>

namespace GameEngine::PageStreaming
{

namespace
{

using WindowValues = std::array<uint32, PageArrivalTimes::kWindow>;

// The nearest-rank `percent` percentile of the first `count` of `values` (count > 0); it reorders them.
uint32 NearestRank(WindowValues& values, uint32 count, uint32 percent)
{
    const uint32 rank = (count * percent + 99u) / 100u; // the smallest rank that holds `percent` of the values
    const auto at = values.begin() + (rank - 1u);
    std::nth_element(values.begin(), at, values.begin() + count);
    return *at;
}

} // namespace

void PageArrivalTimes::Add(PageArrival arrival)
{
    m_Window[m_Total % kWindow] = arrival;
    ++m_Total;
}

PageArrivalSummary PageArrivalTimes::Summary() const
{
    PageArrivalSummary summary;
    summary.Pages = static_cast<uint32>(std::min<uint64>(m_Total, kWindow));
    if (summary.Pages == 0)
        return summary;
    WindowValues frames;
    WindowValues microseconds;
    for (uint32 i = 0; i < summary.Pages; ++i)
    {
        frames[i] = m_Window[i].Frames;
        microseconds[i] = m_Window[i].Microseconds;
    }
    summary.Median = {NearestRank(frames, summary.Pages, 50), NearestRank(microseconds, summary.Pages, 50)};
    summary.Percentile95 = {NearestRank(frames, summary.Pages, 95), NearestRank(microseconds, summary.Pages, 95)};
    summary.Worst = {NearestRank(frames, summary.Pages, 100), NearestRank(microseconds, summary.Pages, 100)};
    return summary;
}

} // namespace GameEngine::PageStreaming
