#include <gtest/gtest.h>

#include "EditorDebugMetrics.h"

#include <cstdint>

namespace
{

using GameEngine::TakeSkippedIndirectDrawsSinceLastSample;

TEST(EditorDebugMetrics, SkippedIndirectDrawsAreTheFrameCountNotTheRunningTotal)
{
    uint64_t lastSampleTotal = 0;
    EXPECT_EQ(TakeSkippedIndirectDrawsSinceLastSample(0, lastSampleTotal), 0u);
    EXPECT_EQ(TakeSkippedIndirectDrawsSinceLastSample(5, lastSampleTotal), 5u) << "a frame that lost 5 draws";
    EXPECT_EQ(TakeSkippedIndirectDrawsSinceLastSample(5, lastSampleTotal), 0u) << "a later frame that lost none";
    EXPECT_EQ(TakeSkippedIndirectDrawsSinceLastSample(8, lastSampleTotal), 3u);
    EXPECT_EQ(lastSampleTotal, 8u);
}

TEST(EditorDebugMetrics, SkippedIndirectDrawsOfARebuiltDeviceCountFromZero)
{
    uint64_t lastSampleTotal = 40;
    EXPECT_EQ(TakeSkippedIndirectDrawsSinceLastSample(2, lastSampleTotal), 2u)
        << "a total below the last sample must not wrap to a huge count";
    EXPECT_EQ(lastSampleTotal, 2u);
}

} // namespace
