// When the Player's --texture-list dump reads the device: after a run of quiet frames, or unsettled
// when the wait runs out.

#include "PlayerTextureListSettle.h"

#include <gtest/gtest.h>

namespace GameEngine
{
namespace
{

constexpr uint64 kBytes = 4096;

// Observes `frames` quiet frames at `bytes`; returns how many of them asked for the dump.
uint32 ObserveQuiet(PlayerTextureListSettle& settle, uint32 frames, uint64 bytes = kBytes)
{
    uint32 ready = 0;
    for (uint32 frame = 0; frame < frames; ++frame)
        ready += settle.Observe(0, 0, bytes) ? 1 : 0;
    return ready;
}

} // namespace

TEST(PlayerTextureListSettle, TheDumpWaitsForAFullRunOfQuietFrames)
{
    PlayerTextureListSettle settle;
    EXPECT_FALSE(settle.Observe(0, 0, kBytes)) << "the first frame has no total to compare with";
    EXPECT_EQ(ObserveQuiet(settle, PlayerTextureListSettle::kQuietFrames - 1), 0u);
    EXPECT_FALSE(settle.Settled());
    EXPECT_TRUE(settle.Observe(0, 0, kBytes));
    EXPECT_TRUE(settle.Settled());
}

TEST(PlayerTextureListSettle, APendingOrRetiredTextureOrAMovedTotalStartsTheCountAgain)
{
    struct Reading
    {
        size_t Pending;
        size_t Retired;
        uint64 Bytes;
    };
    for (const Reading reading : {Reading{1, 0, kBytes}, Reading{0, 1, kBytes}, Reading{0, 0, kBytes + 256}})
    {
        PlayerTextureListSettle settle;
        settle.Observe(0, 0, kBytes);
        ObserveQuiet(settle, PlayerTextureListSettle::kQuietFrames - 1);
        EXPECT_FALSE(settle.Observe(reading.Pending, reading.Retired, reading.Bytes));
        EXPECT_EQ(ObserveQuiet(settle, PlayerTextureListSettle::kQuietFrames - 1, reading.Bytes), 0u);
        EXPECT_TRUE(settle.Observe(0, 0, reading.Bytes));
    }
}

TEST(PlayerTextureListSettle, ARestartWaitsForAnotherFullRun)
{
    PlayerTextureListSettle settle;
    settle.Observe(0, 0, kBytes);
    ASSERT_EQ(ObserveQuiet(settle, PlayerTextureListSettle::kQuietFrames), 1u);
    settle.Restart();
    EXPECT_EQ(ObserveQuiet(settle, PlayerTextureListSettle::kQuietFrames - 1), 0u);
    EXPECT_TRUE(settle.Observe(0, 0, kBytes));
}

TEST(PlayerTextureListSettle, AWaitThatNeverGoesQuietEndsUnsettled)
{
    PlayerTextureListSettle settle;
    uint32 ready = 0;
    for (uint32 frame = 0; frame < PlayerTextureListSettle::kMaxFrames; ++frame)
        ready += settle.Observe(1, 0, kBytes) ? 1 : 0;
    EXPECT_EQ(ready, 1u) << "only the last frame of the wait asks for the dump";
    EXPECT_FALSE(settle.Settled());
}

} // namespace GameEngine
