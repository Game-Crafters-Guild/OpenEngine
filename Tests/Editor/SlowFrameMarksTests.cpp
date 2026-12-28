// The marks over the chart of a paused CPU Profiler panel: the group that a pointer takes, the groups at a width, and
// the frame that each click and each step selects.

#include "Panels/CpuProfiler/SlowFrames/SlowFrameMarks.h"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using GameEngine::Editor::SlowFrameMarks;
using GameEngine::Profiling::CpuProfiler;
using Group = SlowFrameMarks::Group;

constexpr double kMedianMs = 10.0;
// Ten px for each frame of a chart of 101 frames.
constexpr std::size_t kFrameCount = 101;
constexpr float kWidthPx = 1000.0f;

// A reading of `frameCount` frames at the median, except the frames of `slow`.
CpuProfiler::Reading ReadingOf(std::size_t frameCount, std::initializer_list<std::pair<std::size_t, double>> slow)
{
    CpuProfiler::Reading reading;
    reading.frames.resize(frameCount);
    for (std::size_t frame = 0; frame < frameCount; ++frame)
    {
        reading.frames[frame].number = frame + 1;
        reading.frames[frame].totalMs = kMedianMs;
    }
    for (const auto& [frame, totalMs] : slow)
        reading.frames[frame].totalMs = totalMs;
    return reading;
}

SlowFrameMarks MarksOf(std::size_t frameCount, std::initializer_list<std::pair<std::size_t, double>> slow)
{
    return SlowFrameMarks(ReadingOf(frameCount, slow));
}

// The first marked frame of the group that takes a pointer at `x`, if any.
std::optional<std::size_t> FrameAt(const SlowFrameMarks& marks, float widthPx, float x)
{
    const std::vector<Group> groups = marks.GroupsAt(widthPx);
    const auto group =
        std::ranges::find_if(groups, [x](const Group& each) { return x >= each.HitLeft && x < each.HitRight; });
    return group == groups.end() ? std::nullopt : std::optional(marks.Marks()[group->First].Frame);
}

TEST(SlowFrameMarks, APointerTakesTheNearestMarkInReach)
{
    const SlowFrameMarks marks = MarksOf(kFrameCount, {{50, 20.0}, {51, 30.0}});
    ASSERT_EQ(marks.GroupsAt(kWidthPx).size(), 2u);

    EXPECT_EQ(FrameAt(marks, kWidthPx, 504.0f), 50u);
    EXPECT_EQ(FrameAt(marks, kWidthPx, 506.0f), 51u);
    EXPECT_EQ(FrameAt(marks, kWidthPx, 505.0f), 51u) << "halfway, the later mark takes the pointer";
    EXPECT_EQ(FrameAt(marks, kWidthPx, 492.0f), 50u) << "8 px from the mark";
    EXPECT_EQ(FrameAt(marks, kWidthPx, 491.0f), std::nullopt) << "9 px from the mark";
    EXPECT_EQ(FrameAt(marks, kWidthPx, 517.0f), 51u);
    EXPECT_EQ(FrameAt(marks, kWidthPx, 518.5f), std::nullopt);
}

// A frame of a full recording is narrower than 2 px, so a pointer that aims at a mark is often over another frame.
TEST(SlowFrameMarks, APointerBesideTheMiddleOfAMarkTakesItWhenAFrameIsNarrowerThanAPixel)
{
    const SlowFrameMarks marks = MarksOf(CpuProfiler::kFrameHistorySize, {{300, 20.0}});
    for (const float width : {886.0f, 320.0f})
    {
        const float middle = 300.0f / 599.0f * width;
        for (const float offset : {-3.0f, -1.0f, 0.0f, 1.0f, 3.0f})
            EXPECT_EQ(FrameAt(marks, width, middle + offset), 300u) << width << " px wide, " << offset << " px off";
    }
}

TEST(SlowFrameMarks, AMarkAtAnEndOfTheChartStaysWholeInsideIt)
{
    const SlowFrameMarks marks = MarksOf(kFrameCount, {{0, 20.0}, {100, 30.0}});
    const std::vector<Group> groups = marks.GroupsAt(kWidthPx);
    ASSERT_EQ(groups.size(), 2u);
    EXPECT_EQ(groups[0].Left, 0.0f);
    EXPECT_EQ(groups[0].Right, SlowFrameMarks::kMarkWidthPx);
    EXPECT_EQ(groups[1].Right, kWidthPx);
    EXPECT_EQ(FrameAt(marks, kWidthPx, 0.0f), 0u);
    EXPECT_EQ(FrameAt(marks, kWidthPx, kWidthPx - 1.0f), 100u);
    EXPECT_EQ(groups[0].HitLeft, 0.0f);
    EXPECT_EQ(groups[1].HitRight, kWidthPx);
}

TEST(SlowFrameMarks, MarksThatWouldTouchAreOneGroupAtANarrowWidth)
{
    const SlowFrameMarks marks = MarksOf(kFrameCount, {{10, 20.0}, {11, 40.0}, {12, 30.0}, {40, 25.0}});
    EXPECT_EQ(marks.GroupsAt(kWidthPx).size(), 4u);

    const std::vector<Group> narrow = marks.GroupsAt(300.0f);
    ASSERT_EQ(narrow.size(), 2u);
    EXPECT_EQ(narrow[0].First, 0u);
    EXPECT_EQ(narrow[0].Last, 2u);
    EXPECT_FLOAT_EQ(narrow[0].Left, 27.0f);
    EXPECT_FLOAT_EQ(narrow[0].Right, 39.0f);
    EXPECT_TRUE(marks.HoldsSlowest(narrow[0]));
    EXPECT_FALSE(marks.HoldsSlowest(narrow[1]));
    EXPECT_TRUE(marks.Holds(narrow[0], 12));
    EXPECT_FALSE(marks.Holds(narrow[0], 13)) << "an unmarked frame";
    EXPECT_FALSE(marks.Holds(narrow[0], 40));
}

TEST(SlowFrameMarks, AClickOnAGroupSelectsItsSlowestFrameAndThenEachNextOne)
{
    const SlowFrameMarks marks = MarksOf(kFrameCount, {{10, 20.0}, {11, 40.0}, {12, 30.0}});
    const std::vector<Group> groups = marks.GroupsAt(300.0f);
    ASSERT_EQ(groups.size(), 1u);

    std::vector<std::size_t> clicked;
    std::optional<std::size_t> last;
    for (int click = 0; click < 4; ++click)
    {
        last = marks.FrameForClick(groups[0], last);
        clicked.push_back(*last);
    }
    EXPECT_EQ(clicked, (std::vector<std::size_t>{11, 12, 10, 11}));
    EXPECT_EQ(marks.FrameForClick(groups[0], 70), 11u) << "the last click was on another mark";
}

TEST(SlowFrameMarks, AStepGoesToTheNearestSlowFrameAndStopsAtBothEnds)
{
    const SlowFrameMarks marks = MarksOf(kFrameCount, {{10, 20.0}, {11, 40.0}, {60, 30.0}});
    EXPECT_EQ(marks.FrameBefore(60), 11u);
    EXPECT_EQ(marks.FrameBefore(30), 11u);
    EXPECT_EQ(marks.FrameBefore(10), std::nullopt);
    EXPECT_EQ(marks.FrameAfter(10), 11u);
    EXPECT_EQ(marks.FrameAfter(30), 60u);
    EXPECT_EQ(marks.FrameAfter(60), std::nullopt);

    EXPECT_EQ(marks.PositionText(11, false), "slow frame 2 of 3");
    EXPECT_EQ(marks.PositionText(11, true), "2 of 3");
    EXPECT_EQ(marks.PositionText(30, false), "3 slow frames");
    EXPECT_EQ(marks.PositionText(30, true), "3 slow");
    EXPECT_EQ(marks.PausedText(), "Paused: 3 slow frames, at least 1.5 times the median of 10.00 ms");
}

TEST(SlowFrameMarks, ATooltipGivesTheTimeOfAMarkAndTheCountOfAGroup)
{
    const SlowFrameMarks marks =
        MarksOf(kFrameCount, {{10, 20.0}, {11, 40.0}, {12, 30.0}, {40, 25.0}, {41, 26.0}, {80, 15.0}});
    const std::vector<Group> groups = marks.GroupsAt(300.0f);
    ASSERT_EQ(groups.size(), 3u);
    EXPECT_EQ(marks.Describe(groups[0]),
              "3 slow frames, with the slowest of all: 40.00 ms, 4.00x the median\nClick again for the next one");
    EXPECT_EQ(marks.Describe(groups[1]),
              "2 slow frames, slowest 26.00 ms, 2.60x the median\nClick again for the next one");
    EXPECT_EQ(marks.Describe(groups[2]), "Slow frame: 15.00 ms, 1.50x the median");
}

// The file of such a reading says "slowest" for a frame that the chart does not show, so the panel names it.
TEST(SlowFrameMarks, ThePausedTextNamesASlowestFrameThatIsOlderThanTheChart)
{
    CpuProfiler::Reading smooth = ReadingOf(kFrameCount, {});
    smooth.olderWorstFrame = CpuProfiler::FrameHistoryEntry{.totalMs = 70.0};
    const SlowFrameMarks none(smooth);
    EXPECT_TRUE(none.Marks().empty());
    EXPECT_EQ(none.PausedText(), "Paused: no slow frame on the chart, the median is 10.00 ms. "
                                 "The slowest, 70.00 ms, is older than the chart");

    CpuProfiler::Reading slow = ReadingOf(kFrameCount, {{40, 20.0}});
    slow.olderWorstFrame = CpuProfiler::FrameHistoryEntry{.totalMs = 70.0};
    EXPECT_EQ(SlowFrameMarks(slow).PausedText(), "Paused: 1 slow frame, at least 1.5 times the median of 10.00 ms. "
                                                 "The slowest, 70.00 ms, is older than the chart");
}

TEST(SlowFrameMarks, ASmoothRecordingHasTheMarkOfItsSlowestFrameOnly)
{
    const SlowFrameMarks marks = MarksOf(kFrameCount, {{30, 11.0}});
    ASSERT_EQ(marks.Marks().size(), 1u);
    EXPECT_EQ(marks.FrameAfter(0), 30u);
    EXPECT_EQ(marks.FrameBefore(100), 30u);
    EXPECT_EQ(marks.PositionText(0, false), "slowest frame") << "the step buttons go to the slowest frame";
    EXPECT_EQ(marks.PositionText(30, true), "slowest");
    EXPECT_EQ(marks.PausedText(), "Paused: no slow frame on the chart, the median is 10.00 ms");
    EXPECT_EQ(marks.Describe(marks.GroupsAt(kWidthPx)[0]), "Slowest frame: 11.00 ms, 1.10x the median");
}

} // namespace
