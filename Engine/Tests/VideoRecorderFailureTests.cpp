#include <gtest/gtest.h>

#include "Engine/Video/VideoWriterReadyWaitCounts.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Video/AsyncVideoRecorder.h"
#include "Video/VideoWriter.h"
#include "VideoEncodeTestChannel.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

using namespace GameEngine::Video;

#if GE_DEBUG_INSTRUMENTATION
namespace
{

constexpr uint32_t kFrameSide = 256;

// Sets the writer's test failure for one scope and clears it on every way out of the test.
class ScopedVideoWriterFailure
{
public:
    ScopedVideoWriterFailure(VideoWriterTestFailure failure, int64_t frameIndex)
    {
        SetVideoWriterFailureForTest(failure, frameIndex);
    }
    ~ScopedVideoWriterFailure()
    {
        SetVideoWriterFailureForTest(VideoWriterTestFailure::None, 0);
    }
    ScopedVideoWriterFailure(const ScopedVideoWriterFailure&) = delete;
    ScopedVideoWriterFailure& operator=(const ScopedVideoWriterFailure&) = delete;
};

VideoWriterOptions MakeSoftwareOptions(const std::filesystem::path& path)
{
    VideoWriterOptions options;
    options.path = GameEngine::PathToUtf8(path);
    options.width = kFrameSide;
    options.height = kFrameSide;
    options.fps = 30.0;
    options.codec = VideoCodec::H264;
    options.recordAudio = false;
    options.requireHardwareAcceleration = false;
    return options;
}

std::vector<uint8_t> MakeGreyPixels()
{
    return std::vector<uint8_t>(static_cast<size_t>(kFrameSide) * kFrameSide * 4u, 128u);
}

} // namespace
#endif

// Frame 2 of 5 fails as a ready wait that ran out does, on a writer that keeps writing. Frames 3
// and 4, queued before the failure, must not reach the writer: each would take an earlier frame's
// place on the timeline. The failed frame and both queued ones are counted as dropped.
TEST(VideoRecorderFailureTests, FramesQueuedBehindAFailedFrameAreDroppedNotWritten)
{
#if GE_DEBUG_INSTRUMENTATION
    const GameEngine::TestUtils::ScopedTempDir folder(
        GameEngine::TestUtils::MakeUniqueTempDirectory("video-recorder-failure"));
    const ScopedVideoWriterFailure failure(VideoWriterTestFailure::ReadyTimeout, /*frameIndex=*/2);

    GameEngine::Video::Tests::TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeSoftwareOptions(folder.Path() / "failed.mp4")));
    // The first encode job opens the writer on frame 0 before it writes anything, so all five are queued
    // before frame 2 can fail. A Rejected here means frame 2 failed before all five were queued: the assert fails.
    for (int i = 0; i < 5; ++i)
    {
        OwnedVideoFrame frame;
        frame.Width = kFrameSide;
        frame.Height = kFrameSide;
        frame.StrideBytes = kFrameSide * 4u;
        frame.Format = VideoPixelFormat::BGRA8;
        frame.Pixels = MakeGreyPixels();
        ASSERT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Accepted) << "frame " << i;
    }

    bool finishOk = true;
    recorder.Finish({}, "unused success message",
                    [&finishOk](bool ok, const std::string&) { finishOk = ok; },
                    /*wait=*/true);

    const AsyncVideoRecorderStats stats = recorder.GetStats();
    EXPECT_FALSE(finishOk);
    EXPECT_TRUE(stats.Failed);
    EXPECT_NE(stats.LastError.find("within 5 seconds"), std::string::npos) << stats.LastError;
    EXPECT_EQ(stats.SubmittedVideoFrames, 5u);
    EXPECT_EQ(stats.EncodedVideoFrames, 2u) << "frames queued behind the failed one were written";
    EXPECT_EQ(stats.DroppedVideoFrames, 3u);
#else
    GTEST_SKIP() << "The macOS video writer's test failure exists only when GE_DEBUG_INSTRUMENTATION is 1 "
                    "(Debug, DebugFast).";
#endif
}

// Audio submitted before the first frame waits until that frame opens the writer. The second of
// three such chunks fails: the third chunk and the frame after the drain must not reach the writer.
TEST(VideoRecorderFailureTests, AnAudioFailureInTheFirstFramesDrainStopsThatFrame)
{
#if GE_DEBUG_INSTRUMENTATION
    const GameEngine::TestUtils::ScopedTempDir folder(
        GameEngine::TestUtils::MakeUniqueTempDirectory("video-recorder-audio-failure"));
    constexpr uint32_t kChunkFrames = 1024;
    const ScopedVideoWriterFailure failure(VideoWriterTestFailure::AudioReadyTimeout, /*frameIndex=*/kChunkFrames);

    VideoWriterOptions options = MakeSoftwareOptions(folder.Path() / "audio-failed.mp4");
    options.recordAudio = true;
    options.audioChannels = 2;
    options.audioSampleRate = 48000;
    GameEngine::Video::Tests::TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(options));
    for (int i = 0; i < 3; ++i)
    {
        OwnedAudioSamples audio;
        audio.Samples.assign(static_cast<size_t>(kChunkFrames) * 2u, 0.0f);
        audio.FrameCount = kChunkFrames;
        audio.Channels = 2;
        audio.SampleRate = 48000;
        ASSERT_EQ(recorder.SubmitAudioSamples(audio), SubmitResult::Accepted) << "chunk " << i;
    }
    OwnedVideoFrame frame;
    frame.Width = kFrameSide;
    frame.Height = kFrameSide;
    frame.StrideBytes = kFrameSide * 4u;
    frame.Format = VideoPixelFormat::BGRA8;
    frame.Pixels = MakeGreyPixels();
    ASSERT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Accepted);

    recorder.Finish({}, "unused success message", nullptr, /*wait=*/true);

    const AsyncVideoRecorderStats stats = recorder.GetStats();
    EXPECT_TRUE(stats.Failed);
    EXPECT_NE(stats.LastError.find("Audio encoder"), std::string::npos) << stats.LastError;
    EXPECT_EQ(stats.EncodedAudioChunks, 1u);
    EXPECT_EQ(stats.EncodedVideoFrames, 0u) << "the frame after the failed drain was written";
    EXPECT_EQ(stats.DroppedVideoFrames, 1u);
#else
    GTEST_SKIP() << "The macOS video writer's test failure exists only when GE_DEBUG_INSTRUMENTATION is 1 "
                    "(Debug, DebugFast).";
#endif
}

// A write to a writer that has stopped returns at once with the writer's own text, not after the
// 5 s ready bound with a text about the encoder.
TEST(VideoRecorderFailureTests, AWriteToAStoppedWriterReturnsAtOnce)
{
#if GE_DEBUG_INSTRUMENTATION
    const GameEngine::TestUtils::ScopedTempDir folder(
        GameEngine::TestUtils::MakeUniqueTempDirectory("video-writer-stopped"));
    VideoWriter writer;
    ASSERT_TRUE(writer.Open(MakeSoftwareOptions(folder.Path() / "stopped.mp4"))) << writer.GetLastError();

    const std::vector<uint8_t> pixels = MakeGreyPixels();
    VideoFrameView frame;
    frame.Pixels = pixels.data();
    frame.Width = kFrameSide;
    frame.Height = kFrameSide;
    frame.StrideBytes = kFrameSide * 4u;
    frame.Format = VideoPixelFormat::BGRA8;
    ASSERT_TRUE(writer.WriteFrame(frame)) << writer.GetLastError();
    ASSERT_TRUE(writer.WriteFrame(frame)) << writer.GetLastError();

    const ScopedVideoWriterFailure failure(VideoWriterTestFailure::CancelWriter, /*frameIndex=*/2);
    VideoWriterReadyWaitCounts counts;
    SetVideoWriterReadyWaitCountsForTest(&counts);
    const bool wrote = writer.WriteFrame(frame);
    SetVideoWriterReadyWaitCountsForTest(nullptr);

    EXPECT_FALSE(wrote);
    EXPECT_EQ(counts.Waits, 0u) << "the write waited for the input of a stopped writer";
    EXPECT_NE(writer.GetLastError().find("canceled"), std::string::npos) << writer.GetLastError();
    EXPECT_FALSE(writer.Close());
#else
    GTEST_SKIP() << "The macOS video writer's test failure exists only when GE_DEBUG_INSTRUMENTATION is 1 "
                    "(Debug, DebugFast).";
#endif
}

// The writer stops after Close reads its status. Close returns false with the writer's own text,
// and no exception leaves it.
TEST(VideoRecorderFailureTests, AWriterCanceledDuringCloseFailsWithoutAnException)
{
#if GE_DEBUG_INSTRUMENTATION
    const GameEngine::TestUtils::ScopedTempDir folder(
        GameEngine::TestUtils::MakeUniqueTempDirectory("video-writer-cancel-at-close"));
    VideoWriter writer;
    ASSERT_TRUE(writer.Open(MakeSoftwareOptions(folder.Path() / "canceled.mp4"))) << writer.GetLastError();
    const std::vector<uint8_t> pixels = MakeGreyPixels();
    VideoFrameView frame;
    frame.Pixels = pixels.data();
    frame.Width = kFrameSide;
    frame.Height = kFrameSide;
    frame.StrideBytes = kFrameSide * 4u;
    frame.Format = VideoPixelFormat::BGRA8;
    ASSERT_TRUE(writer.WriteFrame(frame)) << writer.GetLastError();
    ASSERT_TRUE(writer.WriteFrame(frame)) << writer.GetLastError();

    const ScopedVideoWriterFailure failure(VideoWriterTestFailure::CancelAtClose, /*frameIndex=*/0);
    bool closed = true;
    EXPECT_NO_THROW(closed = writer.Close());
    EXPECT_FALSE(closed);
    EXPECT_EQ(writer.GetLastError(), "The video writer was canceled");
    EXPECT_FALSE(writer.IsOpen());
#else
    GTEST_SKIP() << "The macOS video writer's test failure exists only when GE_DEBUG_INSTRUMENTATION is 1 "
                    "(Debug, DebugFast).";
#endif
}
