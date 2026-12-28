#pragma once

#include "Core/CpuProfiler.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace GameEngine::Editor
{

/// How slow each frame of a reading is, against the median total of all its frames. The median, because one long hitch
/// pulls a mean up and hides the shorter ones.
class CpuProfileSlowFrames
{
  public:
    using Frame = Profiling::CpuProfiler::FrameHistoryEntry;

    /// A frame is slow from this multiple of the median total.
    static constexpr double kSlowTimesMedian = 1.5;

    explicit CpuProfileSlowFrames(const Profiling::CpuProfiler::Reading& reading);

    /// "slowest" for the slowest frame of the reading, also when it is not slow, "slow" for each other slow frame, else
    /// empty.
    std::string_view MarkOf(const Frame& frame) const;
    /// Of two frames that are as slow, the earlier one is the slowest.
    bool IsSlowest(const Frame& frame) const { return frame.number == m_SlowestNumber; }

    /// The median total. 0 for a reading with no frame.
    double MedianMs() const { return m_MedianMs; }

    /// The total of `frame` divided by the median, rounded down to two decimals: MarkOf compares this same number, so a
    /// ratio that reads 1.50 always has a mark. Empty when the median is 0.
    std::optional<double> TimesMedian(const Frame& frame) const;

  private:
    std::uint64_t m_SlowestNumber = 0;
    double m_MedianMs = 0.0;
};

} // namespace GameEngine::Editor
