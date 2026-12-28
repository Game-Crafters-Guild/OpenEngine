// The clock table of a world's playback: shared clocks, their advance, their release and their rate changes.

#include <gtest/gtest.h>

#include "Engine/Rendering/Playback/PlaybackClockTable.h"
#include "Memory/AllocationCountScope.h"

#include <cmath>
#include <limits>

using GameEngine::Animation::PlaybackStepKind;
using GameEngine::Engine::Renderer::CanonicalStep;
using GameEngine::Engine::Renderer::ClipTime;
using GameEngine::Engine::Renderer::PlaybackClock;
using GameEngine::Engine::Renderer::PlaybackClockMode;
using GameEngine::Engine::Renderer::PlaybackClockTable;
using GameEngine::float32;
using GameEngine::uint32;

namespace
{
constexpr PlaybackClockTable::Lap kOneSecondLap{0.0f, 1.0f, 1.0f};
} // namespace

TEST(PlaybackClockTable, PartsOfOneLapAndSpeedReadOneClockThatAFrameAdvancesOnce)
{
    PlaybackClockTable table;
    const uint32 first = table.AcquireLoop(kOneSecondLap, 1.0f);
    const uint32 second = table.AcquireLoop(kOneSecondLap, 1.0f);
    const uint32 faster = table.AcquireLoop(kOneSecondLap, 2.0f);
    EXPECT_EQ(first, second) << "the same lap at the same speed shares a clock";
    EXPECT_NE(first, faster) << "another speed is another clock";
    EXPECT_EQ(table.GetLiveCount(), 2u);

    table.Advance(0.25);
    const PlaybackClock& clock = table.Get(first);
    EXPECT_FLOAT_EQ(clock.Base, 0.25f);
    EXPECT_FLOAT_EQ(table.Get(faster).Base, 0.5f);
    EXPECT_FLOAT_EQ(ClipTime(clock, clock.Base, 0.5f), 0.75f);
    EXPECT_FLOAT_EQ(ClipTime(clock, clock.Base, 0.875f), 0.125f) << "an offset past the lap's end wraps once";
    EXPECT_EQ(clock.AdvanceCount, 1u);
}

TEST(PlaybackClockTable, ALoopClockKeepsTheFractionOfAStepOfManyLaps)
{
    PlaybackClockTable table;
    const uint32 clock = table.AcquireLoop(PlaybackClockTable::Lap{0.5f, 1.5f, 2.0f}, 1.0f);
    table.Advance(1.0e6 + 0.25);
    EXPECT_NEAR(table.Get(clock).Base, std::fmod(1.0e6 + 0.25, 1.5), 1.0e-4);
    EXPECT_GE(table.Get(clock).Step, 1.5) << "the step keeps its unwrapped length, so a whole lap is seen";

    // A sum that rounds up to the lap's length in float is the lap's start, never the lap's end.
    PlaybackClockTable rounding;
    const uint32 near = rounding.AcquireLoop(kOneSecondLap, 1.0f);
    rounding.Advance(1.0 - 1.0e-9);
    EXPECT_LT(rounding.Get(near).Base, 1.0f);
}

TEST(PlaybackClockTable, AClampClockSettlesAtTheEndAndAHolderAfterItsFirstAdvanceGetsItsOwnClock)
{
    PlaybackClockTable table;
    const uint32 first = table.AcquireClamp(kOneSecondLap, 1.0f, 0.0f);
    EXPECT_EQ(table.AcquireClamp(kOneSecondLap, 1.0f, 0.0f), first) << "holders of one command share the clock";
    table.Advance(0.75);
    EXPECT_NE(table.AcquireClamp(kOneSecondLap, 1.0f, 0.0f), first) << "a clock that moved is not shared again";

    table.Advance(0.75);
    EXPECT_FLOAT_EQ(table.Get(first).Base, 1.0f);
    EXPECT_TRUE(table.Get(first).Settled);
    const uint32 settledAdvances = table.Get(first).AdvanceCount;
    table.Advance(0.75);
    EXPECT_EQ(table.Get(first).AdvanceCount, settledAdvances) << "a settled clock does not move";
    EXPECT_FALSE(table.MovedInLastAdvance(first));
}

TEST(PlaybackClockTable, AReleasedClockStaysReadableForAFrameAndIsThenFreed)
{
    PlaybackClockTable table;
    const uint32 clock = table.AcquireLoop(kOneSecondLap, 1.0f);
    table.Release(clock);
    table.Advance(0.1);
    EXPECT_EQ(table.GetLiveCount(), 1u) << "the frame of the release still reads the clock";
    EXPECT_EQ(table.AcquireLoop(kOneSecondLap, 1.0f), clock) << "a holder that comes back before the free keeps it";
    table.Release(clock);
    table.Advance(0.1);
    table.Advance(0.1);
    EXPECT_EQ(table.GetLiveCount(), 0u);
    EXPECT_EQ(table.GetFreedCount(), 1u);
    EXPECT_EQ(table.GetMadeCount(), 1u);
}

TEST(PlaybackClockTable, ARateChangeOfAllHoldersIsInPlaceAndOfSomeMovesThemToOneClock)
{
    PlaybackClockTable table;
    const uint32 shared = table.AcquireLoop(kOneSecondLap, 1.0f);
    table.AcquireLoop(kOneSecondLap, 1.0f);
    table.Advance(0.25);

    const uint32 moved = table.ChangeRate(shared, 1, 2.0f);
    EXPECT_NE(moved, shared);
    EXPECT_FLOAT_EQ(table.Get(moved).Base, 0.25f) << "the moved holders keep their place";
    EXPECT_EQ(table.Get(moved).HolderCount, 1u);
    EXPECT_EQ(table.Get(shared).HolderCount, 1u);

    const uint64_t made = table.GetMadeCount();
    EXPECT_EQ(table.ChangeRate(shared, 1, 3.0f), shared) << "the only holder changes the rate in place";
    EXPECT_EQ(table.GetMadeCount(), made);
    EXPECT_FLOAT_EQ(table.Get(shared).Speed, 3.0f);
    EXPECT_NE(table.AcquireLoop(kOneSecondLap, 1.0f), shared) << "a clock that changed its rate leaves the intern map";
}

TEST(PlaybackClockTable, AWarmTableAsksForNoMemory)
{
    PlaybackClockTable table;
    table.Reserve(64);
    uint32 clocks[8] = {};
    for (uint32 frame = 0; frame < 4; ++frame)
    {
        for (uint32 i = 0; i < 8; ++i)
            clocks[i] = table.AcquireLoop(kOneSecondLap, 1.0f + static_cast<float32>(i));
        for (uint32 i = 0; i < 8; ++i)
            table.Release(clocks[i]);
        table.Advance(1.0 / 60.0);
    }
    GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    for (uint32 frame = 0; frame < 4; ++frame)
    {
        for (uint32 i = 0; i < 8; ++i)
            clocks[i] = table.AcquireLoop(kOneSecondLap, 1.0f + static_cast<float32>(frame * 8 + i));
        table.ChangeRate(clocks[0], 1, 100.0f + static_cast<float32>(frame));
        for (uint32 i = 0; i < 8; ++i)
            table.Release(clocks[i]);
        table.Advance(1.0 / 60.0);
    }
    EXPECT_EQ(scope.Count(), 0u);
}

TEST(PlaybackClockTable, TheCanonicalStepNamesItsKindFromTheUnwrappedStep)
{
    PlaybackClockTable table;
    const uint32 clock = table.AcquireLoop(kOneSecondLap, 1.0f);
    table.Advance(0.25);
    const PlaybackClock& entry = table.Get(clock);
    EXPECT_EQ(CanonicalStep(entry, ClipTime(entry, entry.BasePrev, 0.5f), 0.5f).Kind, PlaybackStepKind::Forward);
    EXPECT_EQ(CanonicalStep(entry, ClipTime(entry, entry.BasePrev, 0.875f), 0.875f).Kind,
              PlaybackStepKind::Wrapped);
    table.Advance(1.0);
    EXPECT_EQ(CanonicalStep(entry, ClipTime(entry, entry.BasePrev, 0.0f), 0.0f).Kind, PlaybackStepKind::WholeLap);

    const uint32 once = table.AcquireClamp(PlaybackClockTable::Lap{0.0f, 1.0f, 1.0f}, 1.0f, 0.5f);
    table.Advance(2.0);
    const PlaybackClock& settled = table.Get(once);
    const auto arrival = CanonicalStep(settled, ClipTime(settled, settled.BasePrev, 0.0f), 0.0f);
    EXPECT_EQ(arrival.Kind, PlaybackStepKind::Forward);
    EXPECT_FLOAT_EQ(arrival.From, 0.5f);
    EXPECT_FLOAT_EQ(arrival.To, 1.0f) << "the arrival step reaches the lap's end";
}
