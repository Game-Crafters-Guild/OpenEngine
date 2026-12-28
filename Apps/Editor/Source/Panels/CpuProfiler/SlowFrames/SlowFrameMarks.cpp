#include "Panels/CpuProfiler/SlowFrames/SlowFrameMarks.h"

#include "Diagnostics/CpuProfile/CpuProfileSlowFrames.h"
#include "UI/Controls/ChartView.h"

#include <algorithm>
#include <format>
#include <iterator>
#include <string_view>

namespace GameEngine::Editor
{
namespace
{
// Two shapes with less room than this between them become one.
constexpr float kLeastGapPx = 2.0f;
// How far from the middle of a mark a pointer still takes it.
constexpr float kHitReachPx = 8.0f;

std::string TimeText(const SlowFrameMarks::Mark& mark)
{
    std::string text = std::format("{:.2f} ms", mark.TotalMs);
    if (mark.TimesMedian)
        text += std::format(", {:.2f}x the median", *mark.TimesMedian);
    return text;
}
} // namespace

SlowFrameMarks::SlowFrameMarks(const Profiling::CpuProfiler::Reading& reading) : m_FrameCount(reading.frames.size())
{
    const CpuProfileSlowFrames slowFrames(reading);
    m_MedianMs = slowFrames.MedianMs();
    if (reading.olderWorstFrame && slowFrames.IsSlowest(*reading.olderWorstFrame))
        m_OlderSlowestMs = reading.olderWorstFrame->totalMs;
    for (std::size_t frame = 0; frame < reading.frames.size(); ++frame)
    {
        const CpuProfileSlowFrames::Frame& entry = reading.frames[frame];
        if (slowFrames.MarkOf(entry).empty())
            continue;
        const std::optional<double> timesMedian = slowFrames.TimesMedian(entry);
        m_Marks.push_back({frame, entry.totalMs, timesMedian, slowFrames.IsSlowest(entry)});
        m_HasSlowFrame = m_HasSlowFrame || timesMedian.value_or(0.0) >= CpuProfileSlowFrames::kSlowTimesMedian;
    }
}

std::vector<SlowFrameMarks::Group> SlowFrameMarks::GroupsAt(float widthPx) const
{
    std::vector<Group> groups;
    for (std::size_t mark = 0; mark < m_Marks.size(); ++mark)
    {
        const float middle = ChartView::SampleOffsetPx(m_Marks[mark].Frame, m_FrameCount, widthPx);
        // A mark at an end of the chart stays whole inside it.
        const float left = std::clamp(middle - kMarkWidthPx * 0.5f, 0.0f, std::max(0.0f, widthPx - kMarkWidthPx));
        if (groups.empty() || left >= groups.back().Right + kLeastGapPx)
            groups.push_back({.First = mark, .Left = left, .HitLeft = middle - kHitReachPx});
        groups.back().Last = mark;
        groups.back().Right = left + kMarkWidthPx;
        groups.back().HitRight = middle + kHitReachPx;
    }
    for (std::size_t group = 0; group < groups.size(); ++group)
    {
        // Two groups in reach of one place share it halfway between their nearest marks.
        if (group + 1 < groups.size() && groups[group].HitRight > groups[group + 1].HitLeft)
        {
            const float halfway = (groups[group].HitRight + groups[group + 1].HitLeft) * 0.5f;
            groups[group].HitRight = halfway;
            groups[group + 1].HitLeft = halfway;
        }
        groups[group].HitLeft = std::max(groups[group].HitLeft, 0.0f);
        groups[group].HitRight = std::min(groups[group].HitRight, widthPx);
    }
    return groups;
}

const SlowFrameMarks::Mark& SlowFrameMarks::SlowestOf(const Group& group) const
{
    const auto first = m_Marks.begin() + static_cast<std::ptrdiff_t>(group.First);
    const auto end = m_Marks.begin() + static_cast<std::ptrdiff_t>(group.Last) + 1;
    return *std::max_element(first, end, [](const Mark& a, const Mark& b) { return a.TotalMs < b.TotalMs; });
}

bool SlowFrameMarks::Holds(const Group& group, std::size_t frame) const
{
    const auto mark = std::ranges::find(m_Marks, frame, &Mark::Frame);
    const auto index = static_cast<std::size_t>(mark - m_Marks.begin());
    return mark != m_Marks.end() && index >= group.First && index <= group.Last;
}

std::size_t SlowFrameMarks::FrameForClick(const Group& group, std::optional<std::size_t> lastClickedFrame) const
{
    for (std::size_t mark = group.First; mark <= group.Last; ++mark)
    {
        if (m_Marks[mark].Frame == lastClickedFrame)
            return m_Marks[mark == group.Last ? group.First : mark + 1].Frame;
    }
    return SlowestOf(group).Frame;
}

std::optional<std::size_t> SlowFrameMarks::FrameBefore(std::size_t frame) const
{
    const auto next = std::ranges::lower_bound(m_Marks, frame, {}, &Mark::Frame);
    return next == m_Marks.begin() ? std::nullopt : std::optional(std::prev(next)->Frame);
}

std::optional<std::size_t> SlowFrameMarks::FrameAfter(std::size_t frame) const
{
    const auto next = std::ranges::upper_bound(m_Marks, frame, {}, &Mark::Frame);
    return next == m_Marks.end() ? std::nullopt : std::optional(next->Frame);
}

std::string SlowFrameMarks::Describe(const Group& group) const
{
    const Mark& slowest = SlowestOf(group);
    const std::size_t count = group.Last - group.First + 1;
    if (count == 1)
        return std::format("{}: {}", slowest.IsSlowest ? "Slowest frame" : "Slow frame", TimeText(slowest));
    return std::format("{} slow frames, {} {}\nClick again for the next one", count,
                       slowest.IsSlowest ? "with the slowest of all:" : "slowest", TimeText(slowest));
}

std::string SlowFrameMarks::PausedText() const
{
    if (m_MedianMs <= 0.0)
        return "Paused";
    std::string text =
        m_HasSlowFrame
            ? std::format("Paused: {} slow {}, at least {} times the median of {:.2f} ms", m_Marks.size(),
                          m_Marks.size() == 1 ? "frame" : "frames", CpuProfileSlowFrames::kSlowTimesMedian, m_MedianMs)
            : std::format("Paused: no slow frame on the chart, the median is {:.2f} ms", m_MedianMs);
    if (m_OlderSlowestMs)
        text += std::format(". The slowest, {:.2f} ms, is older than the chart", *m_OlderSlowestMs);
    return text;
}

std::string SlowFrameMarks::PositionText(std::size_t frame, bool compact) const
{
    if (!m_HasSlowFrame)
        return compact ? "slowest" : "slowest frame";
    const auto mark = std::ranges::find(m_Marks, frame, &Mark::Frame);
    if (mark != m_Marks.end())
        return std::format("{}{} of {}", compact ? "" : "slow frame ", mark - m_Marks.begin() + 1, m_Marks.size());
    const std::string_view noun = compact ? "" : m_Marks.size() == 1 ? " frame" : " frames";
    return std::format("{} slow{}", m_Marks.size(), noun);
}

} // namespace GameEngine::Editor
