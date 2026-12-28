#include "Diagnostics/CpuProfile/CpuProfileSlowFrames.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// In hundredths: what the division can take off a ratio that is a whole number of hundredths.
constexpr double kDivisionError = 1e-6;

// The middle value, or the mean of the two middle values of an even count. 0 for no value.
double Median(std::vector<double> values)
{
    if (values.empty())
        return 0.0;
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    if (values.size() % 2 != 0)
        return *middle;
    return (*std::max_element(values.begin(), middle) + *middle) * 0.5;
}
} // namespace

CpuProfileSlowFrames::CpuProfileSlowFrames(const Profiling::CpuProfiler::Reading& reading)
{
    std::vector<double> totals;
    totals.reserve(reading.frames.size() + 1);
    double slowestMs = -1.0;
    const auto add = [&](const Frame& frame)
    {
        totals.push_back(frame.totalMs);
        if (frame.totalMs > slowestMs)
        {
            slowestMs = frame.totalMs;
            m_SlowestNumber = frame.number;
        }
    };
    if (reading.olderWorstFrame)
        add(*reading.olderWorstFrame);
    for (const Frame& frame : reading.frames)
        add(frame);
    m_MedianMs = Median(std::move(totals));
}

std::string_view CpuProfileSlowFrames::MarkOf(const Frame& frame) const
{
    if (IsSlowest(frame))
        return "slowest";
    return TimesMedian(frame).value_or(0.0) >= kSlowTimesMedian ? "slow" : "";
}

std::optional<double> CpuProfileSlowFrames::TimesMedian(const Frame& frame) const
{
    if (m_MedianMs <= 0.0)
        return std::nullopt;
    return std::floor(frame.totalMs / m_MedianMs * 100.0 + kDivisionError) / 100.0;
}

} // namespace GameEngine::Editor
