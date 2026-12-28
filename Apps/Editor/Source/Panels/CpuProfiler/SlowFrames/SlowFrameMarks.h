#pragma once

#include "Core/CpuProfiler.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

/// The marked frames of a frozen CPU Profiler chart: how the strip above the chart groups them at a width, and the
/// frame that a click, a key or a button selects next. A frame here is an index into the frames of the reading.
class SlowFrameMarks
{
  public:
    struct Mark
    {
        std::size_t Frame = 0;
        double TotalMs = 0.0;
        // CpuProfileSlowFrames::TimesMedian; empty when the median is 0.
        std::optional<double> TimesMedian;
        bool IsSlowest = false;
    };

    // The marks First to Last, which the strip shows as one shape. Each x is in logical px from the chart's left edge.
    struct Group
    {
        std::size_t First = 0;
        std::size_t Last = 0;
        // The drawn shape.
        float Left = 0.0f;
        float Right = 0.0f;
        // A pointer at HitLeft <= x < HitRight takes this group: it is the nearest one, and it is in reach.
        float HitLeft = 0.0f;
        float HitRight = 0.0f;
    };

    static constexpr float kMarkWidthPx = 6.0f;

    /// The frames that CpuProfileSlowFrames marks in `reading`.
    explicit SlowFrameMarks(const Profiling::CpuProfiler::Reading& reading);

    /// The marks, the oldest frame first.
    const std::vector<Mark>& Marks() const { return m_Marks; }

    /// The groups on a chart of `widthPx`, from left to right.
    std::vector<Group> GroupsAt(float widthPx) const;

    /// Whether `frame` is a marked frame of `group`.
    bool Holds(const Group& group, std::size_t frame) const;
    /// Whether the slowest frame of the reading is in `group`.
    bool HoldsSlowest(const Group& group) const { return SlowestOf(group).IsSlowest; }

    /// The frame that a click on `group` selects: the frame after `lastClickedFrame` when that click was on this group,
    /// else the slowest one. The first frame follows the last.
    std::size_t FrameForClick(const Group& group, std::optional<std::size_t> lastClickedFrame) const;

    /// The nearest marked frame before `frame`, if any.
    std::optional<std::size_t> FrameBefore(std::size_t frame) const;
    /// The nearest marked frame after `frame`, if any.
    std::optional<std::size_t> FrameAfter(std::size_t frame) const;

    /// What `group` holds, for its tooltip: "Slow frame: 12.40 ms, 2.07x the median".
    std::string Describe(const Group& group) const;

    /// The place of `frame` among the slow frames, "slow frame 7 of 23", or their count when it is none of them. When
    /// no frame is slow, the one mark is that of the slowest frame. `compact`: "7 of 23".
    std::string PositionText(std::size_t frame, bool compact) const;

    /// What a paused panel says about its marks: "Paused: 24 slow frames, at least 1.5 times the median of 6.42 ms".
    std::string PausedText() const;

  private:
    // The slowest mark of `group`; of two that are as slow, the earlier one.
    const Mark& SlowestOf(const Group& group) const;

    std::vector<Mark> m_Marks;
    std::size_t m_FrameCount = 0;
    double m_MedianMs = 0.0;
    // False when the one mark is a slowest frame that is not slow.
    bool m_HasSlowFrame = false;
    // The total of the slowest frame when it is older than the chart, and so has no mark.
    std::optional<double> m_OlderSlowestMs;
};

} // namespace GameEngine::Editor
