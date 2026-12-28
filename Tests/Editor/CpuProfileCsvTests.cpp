// The CPU profile's CSV text: the row of each scope, the marks of the slow frames from the profiler to the text, and
// the quoting and the numbers that a spreadsheet reads in every locale.

#include "Diagnostics/CpuProfile/CpuProfileCsv.h"

#include "ScopedCommaLocale.h"

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using GameEngine::Editor::WriteCpuProfileCsv;
using GameEngine::Profiling::CpuProfiler;

constexpr const char* kHeader =
    "frame,frame_total_ms,slow_frame,times_median,depth,scope,thread,calls,total_ms,self_ms\r\n";

CpuProfiler::FrameHistoryEntry FrameOf(std::uint64_t number, double totalMs, const char* scope)
{
    CpuProfiler::FrameHistoryEntry frame;
    frame.number = number;
    frame.totalMs = totalMs;
    frame.rows.push_back({.name = scope, .totalMs = totalMs, .selfMs = totalMs, .callCount = 1});
    return frame;
}

TEST(CpuProfileCsv, AFrameHasARowForEachScopeOfItsTreeAndForEachWorkerScope)
{
    CpuProfiler::Reading reading;
    CpuProfiler::FrameHistoryEntry& frame = reading.frames.emplace_back();
    frame.number = 7;
    frame.totalMs = 12.5;
    frame.rows.push_back({.name = "Update", .totalMs = 12.5, .selfMs = 10.25, .callCount = 1});
    frame.rows.push_back({.name = "Wind", .totalMs = 2.25, .selfMs = 2.25, .callCount = 3, .depth = 1});
    frame.rows.push_back(
        {.name = "Cloth", .totalMs = 0.0625, .selfMs = 0.0625, .callCount = 2, .depth = 1, .onWorker = true});
    frame.workerScopes.push_back({.name = "Terrain.Bake", .totalMs = 40.0, .callCount = 4});

    EXPECT_EQ(WriteCpuProfileCsv(reading),
              std::string(kHeader) +
                  "7,12.5000,slowest,1.00,0,Update,main,1,12.5000,10.2500\r\n"
                  "7,12.5000,slowest,1.00,1,Wind,main,3,2.2500,2.2500\r\n"
                  "7,12.5000,slowest,1.00,1,Cloth,worker,2,0.0625,0.0625\r\n"
                  "7,12.5000,slowest,1.00,,Terrain.Bake,worker,4,40.0000,\r\n");
}

TEST(CpuProfileCsv, AScopeNameWithACommaOrAQuoteIsAQuotedField)
{
    CpuProfiler::Reading reading;
    reading.frames.push_back(FrameOf(3, 1.0, "Pool<Task, 4>::Run(\"idle\")"));

    EXPECT_EQ(WriteCpuProfileCsv(reading),
              std::string(kHeader) +
                  "3,1.0000,slowest,1.00,0,\"Pool<Task, 4>::Run(\"\"idle\"\")\",main,1,1.0000,1.0000\r\n");
}

TEST(CpuProfileCsv, TheDecimalSeparatorIsAPointInALocaleWithACommaSeparator)
{
    CpuProfiler::Reading reading;
    reading.frames.push_back(FrameOf(3, 1234.5, "Update"));
    const GameEngine::TestUtils::ScopedCommaLocale german;
    if (!german.Applied())
        GTEST_SKIP() << "the machine has no locale with a comma as the decimal separator";

    EXPECT_EQ(WriteCpuProfileCsv(reading),
              std::string(kHeader) + "3,1234.5000,slowest,1.00,0,Update,main,1,1234.5000,1234.5000\r\n");
}

TEST(CpuProfileCsv, AWorstFrameOlderThanTheOtherFramesComesFirstAndCountsInTheMedian)
{
    CpuProfiler::Reading reading;
    reading.olderWorstFrame = FrameOf(2, 50.0, "Hitch");
    reading.frames.push_back(FrameOf(11, 2.0, "Update"));
    reading.frames.push_back(FrameOf(12, 10.0, "Update"));
    reading.frames.push_back(FrameOf(13, 6.0, "Update"));
    EXPECT_EQ(WriteCpuProfileCsv(reading),
              std::string(kHeader) +
                  "2,50.0000,slowest,6.25,0,Hitch,main,1,50.0000,50.0000\r\n"
                  "11,2.0000,,0.25,0,Update,main,1,2.0000,2.0000\r\n"
                  "12,10.0000,,1.25,0,Update,main,1,10.0000,10.0000\r\n"
                  "13,6.0000,,0.75,0,Update,main,1,6.0000,6.0000\r\n");
}

// Records the frames of a profiler that is armed anew, from their totals.
struct CpuProfileSlowFramesFixture : ::testing::Test
{
    CpuProfiler& Profiler = CpuProfiler::Get();

    void SetUp() override
    {
        Profiler.SetEnabled(true);
        Profiler.BeginFrame();
        Profiler.ClearFrameHistory();
        ArmAgain();
    }

    void TearDown() override
    {
        Profiler.SetEnabled(false);
        Profiler.ClearFrameHistory();
    }

    void ArmAgain()
    {
        Profiler.SetEnabled(false);
        Profiler.BeginFrame();
        Profiler.SetEnabled(true);
    }

    void Record(const std::vector<double>& totalsMs)
    {
        for (const double totalMs : totalsMs)
        {
            Profiler.PushScope("CsvTest.Frame");
            Profiler.PopScope(totalMs);
            Profiler.BeginFrame();
        }
    }

    // The columns slow_frame and times_median of each frame's row in the CSV text, as "slow|1.71".
    std::vector<std::string> Marks() const
    {
        std::istringstream text(WriteCpuProfileCsv(Profiler.SnapshotReading()));
        std::vector<std::string> marks;
        std::string line;
        std::getline(text, line);
        while (std::getline(text, line))
        {
            std::istringstream fields(line);
            std::string frame, total, mark, timesMedian;
            std::getline(fields, frame, ',');
            std::getline(fields, total, ',');
            std::getline(fields, mark, ',');
            std::getline(fields, timesMedian, ',');
            marks.push_back(mark + "|" + timesMedian);
        }
        return marks;
    }
};

TEST_F(CpuProfileSlowFramesFixture, ASteadyRecordingMarksOnlyItsSlowestFrame)
{
    std::vector<double> totals(40, 7.0);
    totals[12] = 7.7;
    Record(totals);

    std::vector<std::string> expected(40, "|1.00");
    expected[12] = "slowest|1.10";
    EXPECT_EQ(Marks(), expected);
}

TEST_F(CpuProfileSlowFramesFixture, EachSlowFrameIsMarkedWhenATenthOfTheFramesIsSlow)
{
    std::vector<double> totals(100, 7.0);
    std::vector<std::string> expected(100, "|1.00");
    for (std::size_t frame = 5; frame < totals.size(); frame += 10)
    {
        totals[frame] = 14.0;
        expected[frame] = "slow|2.00";
    }
    totals[55] = 21.0;
    expected[55] = "slowest|3.00";
    Record(totals);

    EXPECT_EQ(Marks(), expected);
}

// The mean of these frames is above 12 ms, so a limit from the mean would hide the short hitch.
TEST_F(CpuProfileSlowFramesFixture, ALongHitchDoesNotHideAShortOne)
{
    std::vector<double> totals(20, 7.0);
    totals[4] = 700.0;
    totals[9] = 12.0;
    Record(totals);

    std::vector<std::string> expected(20, "|1.00");
    expected[4] = "slowest|100.00";
    expected[9] = "slow|1.71";
    EXPECT_EQ(Marks(), expected);
}

TEST_F(CpuProfileSlowFramesFixture, AFrameIsSlowFromExactlyOneAndAHalfTimesTheMedian)
{
    Record({8.0, 8.0, 8.0, 11.75, 12.0, 8.0, 20.0});

    EXPECT_EQ(Marks(), (std::vector<std::string>{"|1.00", "|1.00", "|1.00", "|1.46", "slow|1.50", "|1.00",
                                                 "slowest|2.50"}));
}

// The mark and the ratio of a row agree: a filter of 1.50 and more gives the marked frames.
TEST_F(CpuProfileSlowFramesFixture, ARatioThatReadsOneAndAHalfHasAMark)
{
    Record({7.0, 7.0, 7.0, 10.48, 10.5, 7.0, 21.0});
    EXPECT_EQ(Marks(), (std::vector<std::string>{"|1.00", "|1.00", "|1.00", "|1.49", "slow|1.50", "|1.00",
                                                 "slowest|3.00"}));

    // The division of these gives a little less than 1.5.
    Profiler.ClearFrameHistory();
    ArmAgain();
    Record({3.2, 3.2, 3.2, 4.8, 6.4});
    EXPECT_EQ(Marks(), (std::vector<std::string>{"|1.00", "|1.00", "|1.00", "slow|1.50", "slowest|2.00"}));
}

TEST_F(CpuProfileSlowFramesFixture, TheMedianOfAnEvenCountIsTheMeanOfTheTwoMiddleFrames)
{
    Record({20.0, 4.0, 12.0, 8.0});

    EXPECT_EQ(Marks(), (std::vector<std::string>{"slowest|2.00", "|0.40", "|1.20", "|0.80"}));
}

TEST_F(CpuProfileSlowFramesFixture, AMedianOfZeroGivesNoRatioAndNoSlowFrame)
{
    Record({0.0, 5.0, 0.0, 9.0, 0.0});

    EXPECT_EQ(Marks(), (std::vector<std::string>{"|", "|", "|", "slowest|", "|"}));
}

// The file and the chart show the frames on both sides of a pause, so the marks and the median take all of them. A
// reader takes a high peak with no mark for a fault.
TEST_F(CpuProfileSlowFramesFixture, AReadingWithAPauseInItMarksTheSlowFramesOnBothSides)
{
    Record({7.0, 70.0, 7.0, 14.0});
    ArmAgain();
    Record({7.0, 21.0, 7.0, 7.0});

    EXPECT_EQ(Marks(), (std::vector<std::string>{"|1.00", "slowest|10.00", "|1.00", "slow|2.00",
                                                 "|1.00", "slow|3.00", "|1.00", "|1.00"}));
}

TEST_F(CpuProfileSlowFramesFixture, TheSlowestFrameKeepsItsMarkAfterItLeftTheChart)
{
    Record({7.0, 70.0});
    Record(std::vector<double>(CpuProfiler::kFrameHistorySize, 7.0));

    std::vector<std::string> expected(CpuProfiler::kFrameHistorySize + 1, "|1.00");
    expected.front() = "slowest|10.00";
    EXPECT_EQ(Marks(), expected);
}

} // namespace
