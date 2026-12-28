#include "DebugServer/Capture/FrameSequence/FrameSequenceRecording.h"

#include "JobSystem/WorkStealingThreadPool.h"
#include "Platform/Thread.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using GameEngine::Editor::FrameFileFormat;
using GameEngine::Editor::FrameSequenceRecording;
using GameEngine::Editor::kFrameRecordingDefaultFrameRate;
using GameEngine::Editor::kFrameRecordingDefaultMaxFrames;
using GameEngine::Editor::kFrameRecordingEncodePriority;
using GameEngine::Editor::kFrameRecordingMaxEncodes;
using GameEngine::Editor::kFrameRecordingMaxReadbacks;

constexpr double kFrameMs = 1000.0 / 60.0;
constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 32;

size_t CountRows(const std::string& listing)
{
    size_t lines = 0;
    for (char c : listing)
        lines += c == '\n' ? 1u : 0u;
    return lines == 0 ? 0 : lines - 1; // the header row
}

// Presents `frameCount` frames. Each readback resolves `readbackLatency` frames after its
// frame, and each encode finishes on the frame after its readback.
void RunFrames(FrameSequenceRecording& recording, uint32_t frameCount, uint32_t readbackLatency)
{
    std::deque<std::pair<uint32_t, uint32_t>> readbacks; // index, frame it resolves on
    std::deque<uint32_t> encodes;
    for (uint32_t frame = 0; frame < frameCount + readbackLatency + 2; ++frame)
    {
        for (uint32_t index : encodes)
            recording.OnFrameWritten(index, 2.0);
        encodes.clear();
        while (!readbacks.empty() && readbacks.front().second <= frame)
        {
            recording.OnReadbackFinished(readbacks.front().first, kWidth, kHeight);
            encodes.push_back(readbacks.front().first);
            readbacks.pop_front();
        }
        if (frame < frameCount)
            if (const auto index = recording.OnFramePresented(1000 + frame, frame * kFrameMs))
                readbacks.emplace_back(*index, frame + readbackLatency);
    }
}

// A recording whose readbacks and encodes keep up lists every presented frame.
TEST(FrameSequenceRecordingTests, ListsEveryPresentedFrameWhenTheRingKeepsUp)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    RunFrames(recording, 30, 2);
    recording.Stop();

    ASSERT_TRUE(recording.IsDrained());
    const auto summary = recording.GetSummary();
    EXPECT_EQ(30u, summary.Presented);
    EXPECT_EQ(30u, summary.Written);
    EXPECT_EQ(0u, summary.Dropped);
    EXPECT_EQ(30u, CountRows(recording.BuildListing()));
}

// The listing has one row per written frame: its file, its render-graph frame and its time.
TEST(FrameSequenceRecordingTests, ListingRowsNameTheFileTheFrameAndTheTime)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    RunFrames(recording, 3, 2);
    recording.Stop();

    const std::string listing = recording.BuildListing();
    EXPECT_EQ(0u, listing.find("index,renderFrame,msSinceStart,deltaMs,width,height,file\n"));
    EXPECT_NE(std::string::npos, listing.find("0,1000,0,0,64,32,frame_000000.png\n"));
    EXPECT_NE(std::string::npos, listing.find("1,1001,16.667,16.667,64,32,frame_000001.png\n"));
    EXPECT_NE(std::string::npos, listing.find("2,1002,33.333,16.667,64,32,frame_000002.png\n"));
}

// GPU stalls and short presents must not change which simulation steps reach a comparison.
TEST(FrameSequenceRecordingTests, FixedStepRecordsTheAnimationClockAndKeepsGaps)
{
    FrameSequenceRecording recording(4, FrameFileFormat::Raw, 30.0, true);
    constexpr double kPresentTimesMs[] = {8.0, 9.0, 121.0, 123.0};
    for (uint32_t i = 0; i < 4; ++i)
    {
        const auto index = recording.OnFramePresented(100 + i, kPresentTimesMs[i], i + 1, 2.0 + (i + 1) / 30.0);
        ASSERT_TRUE(index);
        if (i == 1)
        {
            recording.OnReadbackLost(*index);
            continue;
        }
        recording.OnReadbackFinished(*index, kWidth, kHeight);
        recording.OnFrameWritten(*index, 1.0);
    }

    EXPECT_FALSE(recording.IsCapturing());
    EXPECT_EQ(0u, recording.GetSummary().Skipped);
    EXPECT_EQ(1u, recording.GetSummary().Dropped);
    const auto listing = recording.BuildListing();
    EXPECT_NE(listing.find("file,simulationStep,animationSeconds\n"), std::string::npos);
    EXPECT_NE(listing.find("frame_000000.rgba,1,2.033333333"), std::string::npos);
    EXPECT_NE(listing.find("frame_000002.rgba,3,2.1\n"), std::string::npos);
    EXPECT_NE(listing.find("frame_000003.rgba,4,2.133333333"), std::string::npos);
    EXPECT_EQ(3u, CountRows(listing));
}

TEST(FrameSequenceRecordingTests, FixedStepCountsApplicationTicksAcrossWindowsAndMissedFrames)
{
    FrameSequenceRecording recording(5, FrameFileFormat::Raw, 30.0, true);
    const auto first = recording.OnFramePresented(88, 30.0, 1, 0.25);
    ASSERT_TRUE(first);
    recording.OnReadbackFinished(*first, kWidth, kHeight);
    recording.OnFrameWritten(*first, 1.0);
    EXPECT_FALSE(recording.OnFramePresented(17, 32.0, 1, 0.25));
    const auto fourth = recording.OnFramePresented(91, 120.0, 4, 0.35);
    ASSERT_TRUE(fourth);
    recording.OnReadbackFinished(*fourth, kWidth, kHeight);
    recording.OnFrameWritten(*fourth, 1.0);
    EXPECT_EQ(4u, recording.TicksTaken());
    EXPECT_EQ(2u, recording.GetSummary().Dropped);
    EXPECT_NE(recording.BuildListing().find("frame_000001.rgba,4,0.35\n"), std::string::npos);

    EXPECT_FALSE(recording.OnFramePresented(104, 550.0, 17, 0.8));
    EXPECT_FALSE(recording.IsCapturing());
    EXPECT_EQ(5u, recording.TicksTaken());
    EXPECT_EQ(2u, recording.GetSummary().Presented);
    EXPECT_EQ(3u, recording.GetSummary().Dropped);
}

TEST(FrameSequenceRecordingTests, MissingViewportUsesOneFixedTickAndReleasesTheCap)
{
    FrameSequenceRecording recording(2, FrameFileFormat::Raw, 30.0, true);
    EXPECT_DOUBLE_EQ(30.0, recording.PresentCapFps());
    recording.OnMissingTarget(1);
    ASSERT_TRUE(recording.IsCapturing());
    const auto index = recording.OnFramePresented(108, 78.0, 2, 0.125);
    ASSERT_TRUE(index);
    recording.OnReadbackFinished(*index, kWidth, kHeight);
    recording.OnFrameWritten(*index, 1.0);
    EXPECT_FALSE(recording.IsCapturing());
    EXPECT_DOUBLE_EQ(0.0, recording.PresentCapFps());
    EXPECT_EQ(2u, recording.TicksTaken());
    EXPECT_EQ(1u, recording.GetSummary().Dropped);
    EXPECT_NE(recording.BuildListing().find("frame_000000.rgba,2,0.125\n"), std::string::npos);

    FrameSequenceRecording normal(1, FrameFileFormat::Png, 30.0);
    normal.OnMissingTarget(1);
    EXPECT_TRUE(normal.IsCapturing());
    EXPECT_EQ(0u, normal.GetSummary().Dropped);
}

// A raw recording names its files .rgba: the RGBA8 bytes with no header.
TEST(FrameSequenceRecordingTests, RawRowsNameRgbaFiles)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Raw, 0.0);
    RunFrames(recording, 2, 2);
    recording.Stop();

    const std::string listing = recording.BuildListing();
    EXPECT_NE(std::string::npos, listing.find("0,1000,0,0,64,32,frame_000000.rgba\n"));
    EXPECT_NE(std::string::npos, listing.find("1,1001,16.667,16.667,64,32,frame_000001.rgba\n"));
}

// The last tick must see the slot freed since the previous tick, so neither clock drops or waits.
TEST(FrameSequenceRecordingTests, TheLastTickCollectsBeforeCheckingTheReadbackLimit)
{
    constexpr uint32_t kLastTick = kFrameRecordingMaxReadbacks + 1;
    for (const bool fixedStep : {false, true})
    {
        SCOPED_TRACE(fixedStep ? "fixed time" : "wall time");
        FrameSequenceRecording recording(kLastTick, FrameFileFormat::Raw, fixedStep ? 30.0 : 0.0, fixedStep);
        for (uint32_t step = 1; step < kLastTick; ++step)
            ASSERT_TRUE(recording.OnFramePresented(step, step, step));

        auto collect = [&] { recording.OnReadbackFinished(0, kWidth, kHeight); };
        auto capture = [&] { EXPECT_TRUE(recording.OnFramePresented(kLastTick, kLastTick, kLastTick)); };
        auto waitForBacklog = [] {
            ADD_FAILURE() << "a slot is free";
            return false;
        };
        recording.Tick(kLastTick, true, collect, capture, waitForBacklog);
        EXPECT_FALSE(recording.IsCapturing());
        EXPECT_EQ(0u, recording.GetSummary().Dropped);
    }
}

// Wall time goes on during a wait, so a sampled frame at a full ring drops at once.
TEST(FrameSequenceRecordingTests, ASampledTickDropsAtAFullRingWithoutWaiting)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Raw, 0.0);
    for (uint32_t frame = 0; frame < kFrameRecordingMaxReadbacks; ++frame)
        ASSERT_TRUE(recording.OnFramePresented(frame, frame * kFrameMs));

    auto capture = [&] { EXPECT_FALSE(recording.OnFramePresented(9, 9 * kFrameMs)); };
    auto waitForBacklog = [] {
        ADD_FAILURE() << "wall time does not wait";
        return false;
    };
    recording.Tick(0, true, [] {}, capture, waitForBacklog);
    EXPECT_TRUE(recording.IsCapturing());
    EXPECT_EQ(1u, recording.GetSummary().Dropped);
    EXPECT_TRUE(recording.GetError().empty());
}

// Fixed time stands still during a wait, so a full backlog costs no step and leaves no gap in the listing.
TEST(FrameSequenceRecordingTests, AFixedStepWaitsForAFullBacklogAndKeepsEveryStep)
{
    constexpr uint32_t kSteps = 3 * kFrameRecordingMaxEncodes;
    for (const bool readbacksStall : {true, false})
    {
        SCOPED_TRACE(readbacksStall ? "readbacks stall" : "encodes stall");
        FrameSequenceRecording recording(kSteps, FrameFileFormat::Raw, 30.0, true);
        std::deque<uint32_t> readbacks;
        std::deque<uint32_t> encodes;
        uint32_t waits = 0;
        bool stalledWorkFinished = false; // set by a wait only
        auto collect = [&] {
            const bool finished = std::exchange(stalledWorkFinished, false);
            if (!encodes.empty() && (readbacksStall || finished))
            {
                recording.OnFrameWritten(encodes.front(), 1.0);
                encodes.pop_front();
            }
            if (!readbacks.empty() && (!readbacksStall || finished))
            {
                recording.OnReadbackFinished(readbacks.front(), kWidth, kHeight);
                encodes.push_back(readbacks.front());
                readbacks.pop_front();
            }
        };
        auto waitForBacklog = [&] {
            ++waits;
            stalledWorkFinished = true;
            return true;
        };
        for (uint32_t step = 1; step <= kSteps; ++step)
        {
            auto capture = [&] {
                if (const auto index = recording.OnFramePresented(step, step * kFrameMs, step, step / 30.0))
                    readbacks.push_back(*index);
            };
            recording.Tick(step, true, collect, capture, waitForBacklog);
        }
        while (!readbacks.empty() || !encodes.empty())
        {
            stalledWorkFinished = true;
            collect();
        }

        EXPECT_LT(0u, waits);
        EXPECT_EQ(kSteps, recording.TicksTaken());
        EXPECT_EQ(0u, recording.GetSummary().Dropped);
        EXPECT_TRUE(recording.GetError().empty());
        const std::string listing = recording.BuildListing();
        EXPECT_EQ(static_cast<size_t>(kSteps), CountRows(listing));
        for (uint32_t index = 0; index < kSteps; ++index)
        {
            const std::string fileAndStep = recording.FrameFileName(index) + ',' + std::to_string(index + 1) + ',';
            EXPECT_NE(std::string::npos, listing.find(fileAndStep)) << fileAndStep;
        }
    }
}

// A step that waits past the limit ends the recording and names itself.
TEST(FrameSequenceRecordingTests, AFixedStepThatWaitsTooLongEndsTheRecordingWithAnError)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Raw, 30.0, true);
    constexpr uint32_t kLastStep = kFrameRecordingMaxReadbacks;
    for (uint32_t step = 1; step <= kLastStep; ++step)
        ASSERT_TRUE(recording.OnFramePresented(step, step * kFrameMs, step));

    constexpr uint32_t kWaitsBeforeTheLimit = 2;
    uint32_t waits = 0;
    auto capture = [] { ADD_FAILURE() << "no slot is free"; };
    auto waitForBacklog = [&] { return ++waits <= kWaitsBeforeTheLimit; };
    recording.Tick(kLastStep + 1, true, [] {}, capture, waitForBacklog);
    recording.Tick(kLastStep + 2, true, [] {}, capture, waitForBacklog);

    EXPECT_EQ(kWaitsBeforeTheLimit + 1, waits);
    EXPECT_FALSE(recording.IsCapturing());
    EXPECT_FALSE(recording.IsDrained());
    EXPECT_EQ(kLastStep, recording.TicksTaken());
    EXPECT_EQ(0u, recording.GetSummary().Dropped);
    EXPECT_EQ("Simulation step 4 waited 20 s for a free slot with 3 readbacks and 0 encodes in flight. "
              "The recording ended at step 3.",
              recording.GetError());
}

// A stop does not wait again. The recording ends at its last step, with no error and no dropped step.
TEST(FrameSequenceRecordingTests, AStopAtAFullBacklogEndsTheRecordingBeforeTheStep)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Raw, 30.0, true);
    constexpr uint32_t kLastStep = kFrameRecordingMaxReadbacks;
    for (uint32_t step = 1; step <= kLastStep; ++step)
        ASSERT_TRUE(recording.OnFramePresented(step, step * kFrameMs, step));

    uint32_t waits = 0;
    auto capture = [] { ADD_FAILURE() << "no slot is free"; };
    auto waitForBacklog = [&] {
        recording.Stop();
        return ++waits == 1;
    };
    recording.Tick(kLastStep + 1, true, [] {}, capture, waitForBacklog);

    EXPECT_EQ(1u, waits);
    EXPECT_FALSE(recording.IsCapturing());
    EXPECT_EQ(kLastStep, recording.TicksTaken());
    EXPECT_EQ(0u, recording.GetSummary().Dropped);
    EXPECT_EQ("", recording.GetError());
}

// The main thread writes the listing. After an error the drive may never finish a write.
TEST(FrameSequenceRecordingTests, ARecordingThatEndedWithAnErrorWritesNoListing)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Raw, 30.0, true);
    constexpr uint32_t kLastStep = kFrameRecordingMaxReadbacks;
    for (uint32_t step = 1; step <= kLastStep; ++step)
        ASSERT_TRUE(recording.OnFramePresented(step, step * kFrameMs, step));

    std::string file;
    for (const bool written : {true, false})
    {
        auto write = [&](const std::string& listing) {
            file = listing;
            return written;
        };
        EXPECT_EQ(written, recording.WriteListing(write));
        EXPECT_EQ(recording.BuildListing(), file);
    }

    recording.Tick(kLastStep + 1, true, [] {}, [] {}, [] { return false; });
    ASSERT_NE("", recording.GetError());
    auto writeThatNeverEnds = [](const std::string&) {
        ADD_FAILURE() << "the main thread would hang here";
        return true;
    };
    EXPECT_FALSE(recording.WriteListing(writeThatNeverEnds));
}

// A full readback ring drops the frame and counts it; the listing holds the others.
TEST(FrameSequenceRecordingTests, AFullReadbackRingDropsTheFrame)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    for (uint32_t frame = 0; frame < kFrameRecordingMaxReadbacks; ++frame)
        ASSERT_TRUE(recording.OnFramePresented(frame, frame * kFrameMs).has_value());
    EXPECT_FALSE(recording.OnFramePresented(9, 9 * kFrameMs).has_value());

    for (uint32_t index = 0; index < kFrameRecordingMaxReadbacks; ++index)
    {
        recording.OnReadbackFinished(index, kWidth, kHeight);
        recording.OnFrameWritten(index, 1.0);
    }
    recording.Stop();

    const auto summary = recording.GetSummary();
    EXPECT_EQ(kFrameRecordingMaxReadbacks + 1, summary.Presented);
    EXPECT_EQ(1u, summary.Dropped);
    EXPECT_EQ(kFrameRecordingMaxReadbacks, summary.Written);
    EXPECT_EQ(static_cast<size_t>(kFrameRecordingMaxReadbacks), CountRows(recording.BuildListing()));
}

// Encodes that fall behind drop new frames instead of queueing pixels without bound.
TEST(FrameSequenceRecordingTests, AnEncodeBacklogDropsTheFrame)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    for (uint32_t frame = 0; frame < kFrameRecordingMaxEncodes; ++frame)
    {
        const auto index = recording.OnFramePresented(frame, frame * kFrameMs);
        ASSERT_TRUE(index.has_value());
        recording.OnReadbackFinished(*index, kWidth, kHeight);
    }
    EXPECT_FALSE(recording.OnFramePresented(99, 99 * kFrameMs).has_value());
    EXPECT_EQ(1u, recording.GetSummary().Dropped);
    EXPECT_FALSE(recording.IsDrained());
}

// A readback whose frame was abandoned counts as a drop and lists no row.
TEST(FrameSequenceRecordingTests, ALostReadbackCountsAsADrop)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    const auto first = recording.OnFramePresented(0, 0.0);
    const auto second = recording.OnFramePresented(1, kFrameMs);
    ASSERT_TRUE(first && second);
    recording.OnReadbackLost(*first);
    recording.OnReadbackFinished(*second, kWidth, kHeight);
    recording.OnFrameWritten(*second, 1.0);
    recording.Stop();

    const auto summary = recording.GetSummary();
    EXPECT_EQ(1u, summary.Dropped);
    EXPECT_EQ(1u, summary.Written);
    const std::string listing = recording.BuildListing();
    EXPECT_EQ(1u, CountRows(listing));
    EXPECT_NE(std::string::npos, listing.find("1,1,16.667,0,64,32,frame_000001.png\n"));
}

// The cap ends the capture: frames after it are neither read back nor counted as presented.
TEST(FrameSequenceRecordingTests, TheFrameCapEndsTheCapture)
{
    FrameSequenceRecording recording(5, FrameFileFormat::Png, 0.0);
    RunFrames(recording, 12, 2);

    EXPECT_FALSE(recording.IsCapturing());
    EXPECT_TRUE(recording.IsDrained());
    const auto summary = recording.GetSummary();
    EXPECT_EQ(5u, summary.Presented);
    EXPECT_EQ(5u, summary.Written);
    EXPECT_EQ(0u, summary.Dropped);
}

// Stop ends the capture at once; frames in flight still finish and list.
TEST(FrameSequenceRecordingTests, StopKeepsTheFramesInFlight)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    const auto index = recording.OnFramePresented(0, 0.0);
    ASSERT_TRUE(index.has_value());
    recording.Stop();
    EXPECT_FALSE(recording.IsCapturing());
    EXPECT_FALSE(recording.OnFramePresented(1, kFrameMs).has_value());
    EXPECT_FALSE(recording.IsDrained());

    recording.OnReadbackFinished(*index, kWidth, kHeight);
    recording.OnFrameWritten(*index, 3.0);
    EXPECT_TRUE(recording.IsDrained());
    EXPECT_EQ(1u, recording.GetSummary().Presented);
    EXPECT_EQ(1u, recording.GetSummary().Written);
}

// A failed write is reported apart from drops and lists no row.
TEST(FrameSequenceRecordingTests, AFailedWriteListsNoRow)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    const auto index = recording.OnFramePresented(0, 0.0);
    ASSERT_TRUE(index.has_value());
    recording.OnReadbackFinished(*index, kWidth, kHeight);
    recording.OnFrameWriteFailed(*index);
    recording.Stop();

    EXPECT_TRUE(recording.IsDrained());
    EXPECT_EQ(1u, recording.GetSummary().Failed);
    EXPECT_EQ(0u, recording.GetSummary().Dropped);
    EXPECT_EQ(0u, CountRows(recording.BuildListing()));
}

// Drops give at most one notice per interval, and only when the count grew.
TEST(FrameSequenceRecordingTests, DropNoticesAreRateLimited)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    EXPECT_FALSE(recording.TakeDropNoticeDue(0.0));
    for (uint32_t frame = 0; frame <= kFrameRecordingMaxReadbacks; ++frame)
        recording.OnFramePresented(frame, frame * kFrameMs);

    EXPECT_TRUE(recording.TakeDropNoticeDue(100.0));
    recording.OnFramePresented(10, 110.0);
    EXPECT_FALSE(recording.TakeDropNoticeDue(500.0));
    EXPECT_TRUE(recording.TakeDropNoticeDue(1100.0));
    EXPECT_FALSE(recording.TakeDropNoticeDue(2500.0));
}

// The encode time of written frames is reported, so a recording states whether PNG keeps up.
TEST(FrameSequenceRecordingTests, TheSummaryReportsTheEncodeTime)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    for (uint32_t frame = 0; frame < 2; ++frame)
    {
        const auto index = recording.OnFramePresented(frame, frame * kFrameMs);
        ASSERT_TRUE(index.has_value());
        recording.OnReadbackFinished(*index, kWidth, kHeight);
        recording.OnFrameWritten(*index, frame == 0 ? 4.0 : 8.0);
    }
    const auto summary = recording.GetSummary();
    EXPECT_DOUBLE_EQ(6.0, summary.EncodeMsMean);
    EXPECT_DOUBLE_EQ(8.0, summary.EncodeMsMax);
    EXPECT_DOUBLE_EQ(kFrameMs, summary.DurationMs);
}

// The default frame rate takes 30 evenly spaced frames in each second of presented frames.
TEST(FrameSequenceRecordingTests, TheDefaultFrameRateTakesThirtyFramesASecond)
{
    FrameSequenceRecording recording(kFrameRecordingDefaultMaxFrames, FrameFileFormat::Png,
                                     kFrameRecordingDefaultFrameRate);
    for (uint32_t frame = 0; frame < 100; ++frame)
        recording.OnFramePresented(frame, 1.0 + frame * 10.0);
    EXPECT_EQ(70u, recording.GetSummary().Skipped);
}

// A frame rate takes the first presented frame at or after each tick of its clock, so
// the frames on disk are evenly spaced. The frames between ticks are skipped, not dropped.
TEST(FrameSequenceRecordingTests, AFrameRateTakesOneFramePerTick)
{
    constexpr double kPresentMs = 10.0;
    FrameSequenceRecording recording(1000, FrameFileFormat::Png, 30.0);
    for (uint32_t frame = 0; frame < 100; ++frame)
    {
        const auto index = recording.OnFramePresented(frame, 1.0 + frame * kPresentMs);
        if (!index)
            continue;
        recording.OnReadbackFinished(*index, kWidth, kHeight);
        recording.OnFrameWritten(*index, 2.0);
    }
    recording.Stop();

    const auto summary = recording.GetSummary();
    EXPECT_EQ(100u, summary.Presented);
    EXPECT_EQ(30u, summary.Written);
    EXPECT_EQ(70u, summary.Skipped);
    EXPECT_EQ(0u, summary.Dropped);
    const std::string listing = recording.BuildListing();
    EXPECT_NE(std::string::npos, listing.find("1,4,41,40,64,32,frame_000001.png\n"));
    EXPECT_NE(std::string::npos, listing.find("2,7,71,30,64,32,frame_000002.png\n"));
}

// The cap counts the frames the clock takes, so maxFrames / frameRate is the recording's length.
TEST(FrameSequenceRecordingTests, TheFrameCapCountsTakenFrames)
{
    constexpr double kPresentMs = 10.0;
    FrameSequenceRecording recording(5, FrameFileFormat::Png, 30.0);
    for (uint32_t frame = 0; frame < 30; ++frame)
    {
        const auto index = recording.OnFramePresented(frame, frame * kPresentMs);
        if (!index)
            continue;
        recording.OnReadbackFinished(*index, kWidth, kHeight);
        recording.OnFrameWritten(*index, 1.0);
    }

    EXPECT_FALSE(recording.IsCapturing());
    const auto summary = recording.GetSummary();
    EXPECT_EQ(5u, summary.Written); // the frames at 0, 40, 70, 110 and 140 ms
    EXPECT_EQ(15u, summary.Presented);
    EXPECT_EQ(10u, summary.Skipped);
}

// Each row gives its frame's size, so raw files of a target that resized stay readable.
TEST(FrameSequenceRecordingTests, ListingRowsCarryTheFrameSize)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Raw, 0.0);
    const auto first = recording.OnFramePresented(0, 0.0);
    const auto second = recording.OnFramePresented(1, kFrameMs);
    ASSERT_TRUE(first && second);
    recording.OnReadbackFinished(*first, 1920, 1080);
    recording.OnReadbackFinished(*second, 1280, 720);
    recording.OnFrameWritten(*first, 1.0);
    recording.OnFrameWritten(*second, 1.0);
    recording.Stop();

    const std::string listing = recording.BuildListing();
    EXPECT_NE(std::string::npos, listing.find("0,0,0,0,1920,1080,frame_000000.rgba\n"));
    EXPECT_NE(std::string::npos, listing.find("1,1,16.667,16.667,1280,720,frame_000001.rgba\n"));
}

// The presented frame rate counts from the first presented frame, not from the start.
TEST(FrameSequenceRecordingTests, ThePresentedFrameRateStartsAtTheFirstFrame)
{
    FrameSequenceRecording recording(100, FrameFileFormat::Png, 0.0);
    for (const double ms : {100.0, 110.0, 120.0})
        recording.OnFramePresented(0, ms);
    EXPECT_DOUBLE_EQ(100.0, recording.GetSummary().PresentedFps);
}

// After a stall, the next tick follows the late frame's time, so the frames after it do not bunch up.
TEST(FrameSequenceRecordingTests, AFrameAfterAStallDoesNotBunchTheNextTicks)
{
    FrameSequenceRecording recording(1000, FrameFileFormat::Png, 10.0);
    for (const double ms : {0.0, 350.0, 360.0, 370.0, 380.0, 390.0, 400.0, 410.0, 450.0})
    {
        const auto index = recording.OnFramePresented(0, ms);
        if (!index)
            continue;
        recording.OnReadbackFinished(*index, kWidth, kHeight);
        recording.OnFrameWritten(*index, 1.0);
    }
    EXPECT_EQ(3u, recording.GetSummary().Written); // the frames at 0, 350 and 400 ms
}

struct Encode
{
    uint32_t Index = 0;
    JobSystem::TaskHandle Job;
};

// Tells the recording about each finished encode and removes it from `encodes`.
void CollectFinishedEncodes(FrameSequenceRecording& recording, std::vector<Encode>& encodes, double encodeMs)
{
    // A job can finish between two polls. Report and remove it from the same observation.
    std::erase_if(encodes, [&](const Encode& encode) {
        if (!encode.Job.IsDone())
            return false;
        recording.OnFrameWritten(encode.Index, encodeMs);
        return true;
    });
}

// The encodes share the lane of the frame's own jobs, so a busy frame cannot hold them back.
TEST(FrameSequenceRecordingTests, EncodesRunAtNormalPriority)
{
    EXPECT_EQ(JobSystem::JobPriority::Normal, kFrameRecordingEncodePriority);
}

// An encode slower than the present interval still writes each frame the clock takes, in order,
// with no drop: 240 fps presented, 60 fps taken, every encode a job that sleeps 8 ms.
TEST(FrameSequenceRecordingTests, ASlowEncodeWritesEveryTakenFrameInOrder)
{
    constexpr double kPresentMs = 1000.0 / 240.0;
    constexpr uint32_t kPresentedFrames = 120;
    constexpr uint32_t kFramesPerTick = 4;
    constexpr auto kEncodeTime = std::chrono::milliseconds(8);

    JobSystem::WorkStealingThreadPool pool{2};
    FrameSequenceRecording recording(1000, FrameFileFormat::Png, 60.0);
    std::vector<Encode> encodes;
    std::optional<uint32_t> readback; // resolves on the next presented frame
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t frame = 0; frame < kPresentedFrames || readback || !encodes.empty(); ++frame)
    {
        const auto due = start + std::chrono::duration<double, std::milli>(frame * kPresentMs);
        if (const auto now = std::chrono::steady_clock::now(); now < due)
            GameEngine::Platform::SleepPrecise(due - now);
        CollectFinishedEncodes(recording, encodes, static_cast<double>(kEncodeTime.count()));
        if (readback)
        {
            recording.OnReadbackFinished(*readback, kWidth, kHeight);
            encodes.push_back(Encode{*readback, pool.Submit([kEncodeTime] { std::this_thread::sleep_for(kEncodeTime); },
                                                            kFrameRecordingEncodePriority)});
            readback.reset();
        }
        if (frame < kPresentedFrames)
            readback = recording.OnFramePresented(frame, 1.0 + frame * kPresentMs);
    }

    const auto summary = recording.GetSummary();
    EXPECT_EQ(0u, summary.Dropped);
    EXPECT_EQ(kPresentedFrames / kFramesPerTick, summary.Written);
    const std::string listing = recording.BuildListing();
    size_t previousRow = 0;
    for (uint32_t index = 0; index < summary.Written; ++index)
    {
        const std::string row = '\n' + std::to_string(index) + ',' + std::to_string(index * kFramesPerTick) + ',';
        const size_t at = listing.find(row);
        ASSERT_NE(std::string::npos, at) << row;
        EXPECT_LT(previousRow, at);
        previousRow = at;
    }
}

// The recording asks for a present cap at twice its frame rate while it captures, and for none after.
TEST(FrameSequenceRecordingTests, ThePresentCapHoldsWhileTheRecordingCaptures)
{
    FrameSequenceRecording stopped(100, FrameFileFormat::Png, 60.0);
    EXPECT_DOUBLE_EQ(120.0, stopped.PresentCapFps());
    stopped.Stop();
    EXPECT_DOUBLE_EQ(0.0, stopped.PresentCapFps());

    FrameSequenceRecording capped(1, FrameFileFormat::Png, 60.0);
    capped.OnFramePresented(0, 0.0);
    EXPECT_DOUBLE_EQ(0.0, capped.PresentCapFps());

    const FrameSequenceRecording everyFrame(100, FrameFileFormat::Png, 0.0);
    EXPECT_DOUBLE_EQ(0.0, everyFrame.PresentCapFps());
}

// The frame limiter holds each present to at least the cap interval and adds up to 1 ms of jitter.
// At the present cap, every tick of the clock still takes a frame: 2 s at 60 fps writes 120 frames.
TEST(FrameSequenceRecordingTests, PresentsAtTheCapFillEveryTick)
{
    constexpr uint32_t kTicks = 120;
    constexpr double kDurationMs = kTicks * kFrameMs;
    constexpr uint32_t kJitterSteps = 11;
    constexpr double kJitterStepMs = 0.1;

    FrameSequenceRecording recording(1000, FrameFileFormat::Png, 60.0);
    const double capIntervalMs = 1000.0 / recording.PresentCapFps();
    double ms = 0.0;
    for (uint32_t frame = 0; ms < kDurationMs; ++frame)
    {
        if (const auto index = recording.OnFramePresented(frame, ms))
        {
            recording.OnReadbackFinished(*index, kWidth, kHeight);
            recording.OnFrameWritten(*index, 1.0);
        }
        ms += capIntervalMs + (frame * 7 % kJitterSteps) * kJitterStepMs;
    }

    EXPECT_EQ(kTicks, recording.GetSummary().Written);
}

} // namespace
