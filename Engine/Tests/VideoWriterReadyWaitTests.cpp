#include <gtest/gtest.h>

#include "Engine/Video/VideoWriterReadyWaitCounts.h"
#include "TestTempDir.h"
#include "Video/VideoWriter.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

using namespace GameEngine::Video;

#if GE_DEBUG_INSTRUMENTATION
namespace
{

constexpr uint32_t kBurstWidth = 3840;
constexpr uint32_t kBurstHeight = 2160;
constexpr uint32_t kBurstFrames = 120;
constexpr uint32_t kBytesPerPixel = 4;

// Rows of hashed BGRA texels, taller than one frame: frame i starts at row i, so each
// frame of the burst differs and the encoder gets content it cannot compress to nothing.
std::vector<uint8_t> MakeScrollingTexels(uint32_t width, uint32_t rows)
{
    std::vector<uint8_t> texels(static_cast<size_t>(width) * rows * kBytesPerPixel);
    for (uint32_t row = 0; row < rows; ++row)
    {
        for (uint32_t column = 0; column < width; ++column)
        {
            const uint32_t hash = (column * 2654435761u) ^ (row * 40503u) ^ ((column + row) * 97u);
            uint8_t* texel = texels.data() + (static_cast<size_t>(row) * width + column) * kBytesPerPixel;
            texel[0] = static_cast<uint8_t>(hash >> 8);
            texel[1] = static_cast<uint8_t>(hash >> 16);
            texel[2] = static_cast<uint8_t>(hash >> 24);
            texel[3] = 255;
        }
    }
    return texels;
}

VideoFrameView MakeFrameView(const uint8_t* pixels, uint32_t width, uint32_t height)
{
    VideoFrameView frame;
    frame.Pixels = pixels;
    frame.Width = width;
    frame.Height = height;
    frame.StrideBytes = width * kBytesPerPixel;
    frame.Format = VideoPixelFormat::BGRA8;
    return frame;
}

} // namespace
#endif

// A burst of 4K frames fills the encoder input's queue. Each wait for room must end on the
// input's own change, not on a poll. The drain drops stale signals, so a wait takes about one
// wakeup; none is found by the re-read.
TEST(VideoWriterReadyWaitTests, EncoderBackpressureWakesOncePerChange)
{
#if GE_DEBUG_INSTRUMENTATION
    const GameEngine::TestUtils::ScopedTempDir folder(GameEngine::TestUtils::MakeUniqueTempDirectory("video-ready-wait"));
    VideoWriterOptions options;
    options.path = (folder.Path() / "burst.mp4").string();
    options.width = kBurstWidth;
    options.height = kBurstHeight;
    options.fps = 60.0;
    options.codec = VideoCodec::H264;
    options.recordAudio = false;

    const std::vector<uint8_t> texels = MakeScrollingTexels(kBurstWidth, kBurstHeight + kBurstFrames);
    VideoWriter writer;
    if (!writer.Open(options))
        GTEST_SKIP() << "the hardware encoder refused the writer: " << writer.GetLastError();

    VideoWriterReadyWaitCounts counts;
    SetVideoWriterReadyWaitCountsForTest(&counts);
    uint32_t written = 0;
    for (uint32_t frameIndex = 0; frameIndex < kBurstFrames; ++frameIndex)
    {
        const uint8_t* firstRow = texels.data() + static_cast<size_t>(frameIndex) * kBurstWidth * kBytesPerPixel;
        if (!writer.WriteFrame(MakeFrameView(firstRow, kBurstWidth, kBurstHeight)))
            break;
        ++written;
    }
    SetVideoWriterReadyWaitCountsForTest(nullptr);
    const std::string writeError = writer.GetLastError();
    const bool closed = writer.Close();

    const uint32_t waits = counts.Waits;
    const uint32_t wakeups = counts.Wakeups;
    RecordProperty("Waits", std::to_string(waits));
    RecordProperty("Wakeups", std::to_string(wakeups));
    RecordProperty("RecheckHits", std::to_string(counts.RecheckHits));

    ASSERT_EQ(written, kBurstFrames) << writeError;
    ASSERT_TRUE(closed) << writer.GetLastError();
    if (waits == 0)
        GTEST_SKIP() << "encoder applied no backpressure; the wait was not exercised";
    EXPECT_GT(wakeups, 0u) << "the wait counted no wakeup";
    EXPECT_EQ(counts.RecheckHits, 0u) << "a re-read found the input ready without a notification";
    EXPECT_LE(wakeups, waits + waits / 2 + 1) << "waits " << waits << ", wakeups " << wakeups;
#else
    GTEST_SKIP() << "The macOS video writer counts its ready waits only when GE_DEBUG_INSTRUMENTATION is 1 "
                    "(Debug, DebugFast).";
#endif
}
