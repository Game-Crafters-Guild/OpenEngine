#pragma once

// GPU time of a span of passes for the device cost tests: the passes a span is sized to, the span's time from the
// query pool, and the median and spread of a figure over the timed rounds, recorded as test properties.

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/QueryPool.h"
#include "Types/Types.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine::TestUtils
{

// The passes of a span are set so that a span of the calibrated pass lasts about this long: an intrusion of outside
// work on the GPU of about 3 ms stays under a fifth of a span, and the median of the paired rounds sets it aside.
inline constexpr double kTargetSpanMs = 16.0;
// A median span shorter than this is short against that noise, and its figures do not stand. Half the target: a
// GPU clock that rises after the calibration makes the spans shorter, but not this short.
inline constexpr double kMinSpanMs = 8.0;
// A measured difference stands only when it is more than this many times its spread. A quiet machine's page direct
// read is 11 to 88 times its spread and a busy one's at most 1.43 times; at 1, busy figures stand far from quiet ones.
inline constexpr double kMinDifferenceOverSpread = 2.0;
inline constexpr uint32 kCalibrationPasses = 8u;
inline constexpr uint32 kWarmPasses = 32u;
inline constexpr uint32 kMinPassesPerSpan = 4u;
// Metal builds its pool from the default Config and takes four samples a render encoder; a span's list holds its
// passes and two guard passes: (240 + 2) x 4 = 968 of 1,024. Vulkan takes two timestamps a span and needs no such cap.
inline constexpr uint32 kMaxEncoderSpanPasses = 240u;
static_assert((kMaxEncoderSpanPasses + 2u) * 4u <= Rendering::IQueryPool::Config{}.MaxTimestampQueries,
              "a span's render encoders need more timestamp samples than the default query pool holds");
// A calibration that asks for more passes a span than this is broken and fails before any span is recorded. On an
// Apple M4 Max a span of kTargetSpanMs holds 54 to 69 passes of either cost test: a GPU 14 times as fast still fits.
inline constexpr uint32 kMaxPassesPerSpan = 1024u;

// The most passes a span holds: kMaxEncoderSpanPasses on an EncoderSpan pool, else kMaxPassesPerSpan.
inline uint32 PassesPerSpanCap(bool encoderSpans)
{
    return encoderSpans ? kMaxEncoderSpanPasses : kMaxPassesPerSpan;
}

// The passes that make a span last about kTargetSpanMs, from a span of `passes` passes that lasted `spanMs`. More
// than kMaxPassesPerSpan fails by name; an EncoderSpan pool caps them at kMaxEncoderSpanPasses.
inline void PassesPerSpanFor(double spanMs, uint32 passes, bool encoderSpans, const std::string& name, uint32& outPasses)
{
    const double wanted = std::ceil(kTargetSpanMs * double(passes) / spanMs);
    ASSERT_LE(wanted, double(kMaxPassesPerSpan))
        << name << ": a span of " << passes << " passes lasted " << spanMs << " ms, so a span of " << kTargetSpanMs
        << " ms needs more passes than kMaxPassesPerSpan";
    outPasses = std::clamp(uint32(wanted), kMinPassesPerSpan, PassesPerSpanCap(encoderSpans));
}

// The GPU time of the span between two timestamps. Where the pool sums a span's own encoders (Metal), a failed sum
// fails the test: the end minus the begin would also count the gaps between encoders. Elsewhere the pair is the time.
inline void ReadSpanMs(Rendering::IQueryPool& pool, uint32 beginQuery, uint32 endQuery, const std::string& name,
                       double& outMs)
{
    using Rendering::TimestampSemantics;
    Rendering::QueryResult begin{};
    Rendering::QueryResult end{};
    // Metal leaves a span's timestamps unresolved when its encoders find the pool's samples spent.
    const char* unavailable = pool.GetTimestampSemantics() == TimestampSemantics::EncoderSpan
                                  ? ": no timestamp (also when the pool's samples ran out, four a render encoder)"
                                  : ": no timestamp";
    ASSERT_TRUE(pool.GetTimestampResult(beginQuery, begin) && begin.Available) << name << unavailable;
    ASSERT_TRUE(pool.GetTimestampResult(endQuery, end) && end.Available) << name << unavailable;
    uint64_t ticks = 0;
    const char* spanFailed = pool.GetTimestampSemantics() == TimestampSemantics::EncoderSpan
                                 ? ": the span's encoders could not be summed"
                                 : ": the span ends before it begins";
    ASSERT_TRUE(pool.GetTimestampSpanTicks(beginQuery, endQuery, ticks)) << name << spanFailed;
    outMs = pool.TimestampToMs(ticks);
}

// Records `passes` passes between two timestamps with one guard pass on each side, in a command list of its own so
// that no two spans share an encoder, submits it, waits for the GPU and returns the span's time in `outMs`. A
// timestamp that lands on a neighboring pass lands on a guard pass.
inline void TimeSpanOfPasses(Rendering::IDevice& device, Rendering::IQueryPool& pool, uint32 passes,
                             const std::function<void(Rendering::CommandList&)>& recordGuardPass,
                             const std::function<void(Rendering::CommandList&)>& recordPass, const std::string& name,
                             double& outMs)
{
    const uint32 frameSlot = device.GetFrameIndex();
    pool.BeginFrame(frameSlot);
    auto list = device.CreateCommandList(Rendering::IDevice::QueueType::Graphics);
    list->Begin();
    pool.ResetQueries(list.get());
    recordGuardPass(*list);
    const uint32 beginQuery = pool.WriteTimestamp(list.get(), Rendering::TimestampPoint::SpanBegin);
    for (uint32 pass = 0; pass < passes; ++pass)
        recordPass(*list);
    const uint32 endQuery = pool.WriteTimestamp(list.get(), Rendering::TimestampPoint::SpanEnd);
    recordGuardPass(*list);
    list->End();
    device.ExecuteCommandLists({list.get()});
    device.WaitForIdle();
    pool.BeginFrame(frameSlot);
    ASSERT_NO_FATAL_FAILURE(ReadSpanMs(pool, beginQuery, endQuery, name, outMs));
}

// `values` is not empty.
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

// Records <key> as the median of `values` and <key>Spread as their max minus their min.
inline void RecordMedianAndSpread(const std::string& key, const std::vector<double>& values, int decimals)
{
    const MedianAndSpread figure = MedianAndSpreadOf(values);
    ::testing::Test::RecordProperty(key, std::format("{:.{}f}", figure.Value, decimals));
    ::testing::Test::RecordProperty(key + "Spread", std::format("{:.{}f}", figure.Spread, decimals));
}

// One value for each round that has one: `figure` of that round's times.
template <typename Round, typename Figure>
std::vector<double> FigureOfEachRound(const std::vector<Round>& rounds, Figure figure)
{
    std::vector<double> values;
    values.reserve(rounds.size());
    for (const Round& times : rounds)
    {
        const std::optional<double> value = figure(times);
        if (value.has_value())
            values.push_back(*value);
    }
    return values;
}

} // namespace GameEngine::TestUtils
