// The countdown of a WitnessSchedule: the frames on which a stream witnesses its kept result.
#include "Rendering/Core/WitnessSchedule.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

using GameEngine::Rendering::WitnessSchedule;

// A stream witnesses first at frame 1 + seed * 23 % kInterval and then every kInterval frames; seeds 0 and 1 never
// witness in the same frame.
TEST(WitnessSchedule, AStreamWitnessesAtTheFrameOfItsSeedAndThenEveryInterval)
{
    std::vector<std::vector<uint32_t>> witnessFrames(4);
    for (uint64_t seed = 0; seed < witnessFrames.size(); ++seed)
    {
        WitnessSchedule schedule(seed);
        for (uint32_t frame = 1; frame <= 2u * WitnessSchedule::kInterval + 1u; ++frame)
        {
            schedule.Advance();
            if (schedule.TakeWitness(false))
                witnessFrames[seed].push_back(frame);
        }
        ASSERT_GE(witnessFrames[seed].size(), 2u) << "seed " << seed;
        EXPECT_EQ(witnessFrames[seed][0], 1u + seed * 23u % WitnessSchedule::kInterval) << "seed " << seed;
        EXPECT_EQ(witnessFrames[seed][1] - witnessFrames[seed][0], WitnessSchedule::kInterval) << "seed " << seed;
    }
    for (const uint32_t frame : witnessFrames[0])
        EXPECT_EQ(std::count(witnessFrames[1].begin(), witnessFrames[1].end(), frame), 0) << "frame " << frame;
}
