#pragma once

// The median and the spread of a figure over the timed rounds of a test or a bench.

#include <algorithm>
#include <vector>

namespace GameEngine::TestUtils
{

// `values` is not empty. For an even count it gives the upper of the two middle values.
inline double Median(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

// A figure over the rounds: its median and its spread, the max minus the min.
struct MedianAndSpread
{
    double Value = 0.0;
    double Spread = 0.0;
};

// `values` is not empty.
inline MedianAndSpread MedianAndSpreadOf(const std::vector<double>& values)
{
    const auto [lowest, highest] = std::minmax_element(values.begin(), values.end());
    return {Median(values), *highest - *lowest};
}

} // namespace GameEngine::TestUtils
