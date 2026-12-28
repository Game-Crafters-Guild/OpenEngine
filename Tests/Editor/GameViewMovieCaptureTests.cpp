#include <gtest/gtest.h>

#include "GameView/GameViewMovieCapture.h"
#include "MovieRecorderController.h"
#include "Video/AsyncVideoRecorder.h"
#include "VideoEncodeTestChannel.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>

namespace GameEngine::Editor
{
struct GameViewMovieCaptureTestAccess
{
    // The state a stop or the frame limit leaves behind: the session is closed
    // and the encoder still holds the file. A started recorder that was never
    // finished is that encoder, held open for as long as the test needs.
    static void InstallUnfinishedRecorder(GameViewMovieCapture& capture,
                                          std::shared_ptr<Video::AsyncVideoRecorder> recorder)
    {
        std::lock_guard<std::mutex> lock(capture.m_MovieRecorderMutex);
        capture.m_MovieRecorder = std::move(recorder);
    }

    static std::shared_ptr<Video::AsyncVideoRecorder> Recorder(GameViewMovieCapture& capture)
    {
        std::lock_guard<std::mutex> lock(capture.m_MovieRecorderMutex);
        return capture.m_MovieRecorder;
    }

    static std::string WithEditorEncoderAdvice(std::string writerError)
    {
        return GameViewMovieCapture::WithEditorEncoderAdvice(std::move(writerError));
    }

    // The text that the status line receives when the recorder finishes.
    static std::string StatusAfterFinish(bool ok, const std::string& finalMessage)
    {
        std::string status;
        GameViewMovieCapture::ReportFinishedRecording(
            "ge_movie_capture_status_report.mp4", 0, [&status](const std::string& message) { status = message; }, ok,
            finalMessage);
        return status;
    }

    // GPU readbacks that never resolve fill the queue until the capture waits for the recorder. False when
    // the capture still takes frames with more readbacks waiting than its queue can hold.
    [[nodiscard]] static bool FillReadbacksUntilBackpressure(GameViewMovieCapture& capture)
    {
        constexpr size_t kMoreThanTheQueueHolds = 1024;
        while (!capture.HasMovieBackpressure() && capture.m_MovieReadbacks.size() < kMoreThanTheQueueHolds)
        {
            capture.m_MovieReadbacks.push_back({std::make_shared<Rendering::RGReadbackTicket>()});
            capture.m_MovieFrames.Declare();
        }
        return capture.HasMovieBackpressure();
    }

    static bool WaitForMovieBackpressure(GameViewMovieCapture& capture) { return capture.WaitForMovieBackpressure(); }
};
} // namespace GameEngine::Editor

namespace
{
using GameEngine::Editor::GameViewMovieCapture;
using GameEngine::Editor::GameViewMovieCaptureTestAccess;
namespace Video = GameEngine::Video;

// A size the software H.264 encoder opens at.
constexpr uint32_t kFrameWidth = 128;
constexpr uint32_t kFrameHeight = 96;

Video::VideoWriterOptions MakeOptions(const char* fileName)
{
    Video::VideoWriterOptions options;
    options.path = (std::filesystem::temp_directory_path() / fileName).string();
    options.width = kFrameWidth;
    options.height = kFrameHeight;
    options.fps = 30.0;
    options.codec = Video::VideoCodec::H264;
    options.recordAudio = false;
    options.requireHardwareAcceleration = false;
    return options;
}

// The frame the GPU readback would hand the recorder. The first frame makes the
// encoder thread open the file, so the close after it takes real time.
void SubmitOneFrame(Video::AsyncVideoRecorder& recorder)
{
    Video::OwnedVideoFrame frame;
    frame.Width = kFrameWidth;
    frame.Height = kFrameHeight;
    frame.StrideBytes = kFrameWidth * 4u;
    frame.Format = Video::VideoPixelFormat::BGRA8;
    frame.Pixels.assign(static_cast<size_t>(frame.StrideBytes) * kFrameHeight, 0u);
    frame.TimestampSeconds = 0.0;
    ASSERT_EQ(recorder.SubmitVideoFrame(frame), Video::SubmitResult::Accepted);
}

// The writer's text for a hardware encoder that refused the recording.
std::string RefusedHardwareEncoderText()
{
    return std::format("The h264_mf encoder failed to open (Generic error in an external library). "
                       "pass {}=false to use the software encoder",
                       GameEngine::Video::kRequireHardwareAccelerationOptionName);
}

TEST(GameViewMovieCaptureStatusTest, RecordingStaysTrueWhileTheEncoderStillHoldsTheFile)
{
    Video::Tests::TestEncodeChannel encode;
    GameViewMovieCapture capture(nullptr, encode.Channel);
    auto recorder = std::make_shared<Video::AsyncVideoRecorder>(encode.Channel);
    ASSERT_TRUE(recorder->Start(MakeOptions("ge_movie_capture_status_unfinished.mp4")));
    GameViewMovieCaptureTestAccess::InstallUnfinishedRecorder(capture, recorder);

    const auto closing = capture.GetRecordingStatus();
    EXPECT_TRUE(closing.Recording) << "the status reads done while the encoder has not closed the container";
    EXPECT_TRUE(closing.Finalizing);

    recorder->CancelAndWait();
    const auto closed = capture.GetRecordingStatus();
    EXPECT_FALSE(closed.Recording);
    EXPECT_FALSE(closed.Finalizing);
}

TEST(GameViewMovieCaptureStatusTest, AStopThatWaitsLeavesNothingRecording)
{
    Video::Tests::TestEncodeChannel encode;
    GameViewMovieCapture capture(nullptr, encode.Channel);
    ASSERT_TRUE(capture.StartRecording(MakeOptions("ge_movie_capture_status_stop.mp4"), 0));

    const auto capturing = capture.GetRecordingStatus();
    EXPECT_TRUE(capturing.Recording);
    EXPECT_FALSE(capturing.Finalizing);

    capture.StopRecording("stopped by the test", /*waitForFinalization=*/true);
    const auto stopped = capture.GetRecordingStatus();
    EXPECT_FALSE(stopped.Recording);
    EXPECT_FALSE(stopped.Finalizing);
}

// A stop that does not wait (the frame limit's path) leaves the encoder closing
// the file on its thread. The capture keeps the recorder until it reports the
// file closed, so the status never reads done before the file is complete.
TEST(GameViewMovieCaptureStatusTest, AStopThatDoesNotWaitReadsRecordingUntilTheFileIsClosed)
{
    Video::Tests::TestEncodeChannel encode;
    GameViewMovieCapture capture(nullptr, encode.Channel);
    const Video::VideoWriterOptions options = MakeOptions("ge_movie_capture_status_closing.mp4");
    ASSERT_TRUE(capture.StartRecording(options, 0));
    const auto recorder = GameViewMovieCaptureTestAccess::Recorder(capture);
    ASSERT_NE(recorder, nullptr);
    SubmitOneFrame(*recorder);

    capture.StopRecording("stopped by the test", /*waitForFinalization=*/false);
    const auto closing = capture.GetRecordingStatus();
    EXPECT_TRUE(closing.Recording || recorder->IsFinalized())
        << "the status reads done while the encoder is still closing the file";

    recorder->WaitForFinalization();
    const auto closed = capture.GetRecordingStatus();
    EXPECT_FALSE(closed.Recording);
    EXPECT_EQ(closed.Failure, "");
    EXPECT_TRUE(std::filesystem::exists(options.path));
    std::error_code error;
    std::filesystem::remove(options.path, error);
}

// A file the encoder cannot open ends the recording with its failure in the
// status, so a caller can tell it from a finished file.
TEST(GameViewMovieCaptureStatusTest, AnEncoderThatCannotOpenTheFileReportsTheFailure)
{
    Video::Tests::TestEncodeChannel encode;
    GameViewMovieCapture capture(nullptr, encode.Channel);
    Video::VideoWriterOptions options = MakeOptions("unused.mp4");
    options.path = "/ge_movie_capture_test_missing_dir/ge_movie_capture_status_failure.mp4";
    ASSERT_TRUE(capture.StartRecording(options, 0));
    SubmitOneFrame(*GameViewMovieCaptureTestAccess::Recorder(capture));

    capture.StopRecording("stopped by the test", /*waitForFinalization=*/true);
    const auto failed = capture.GetRecordingStatus();
    EXPECT_FALSE(failed.Recording);
    EXPECT_NE(failed.Failure.find("Movie capture failed"), std::string::npos) << "failure: '" << failed.Failure << "'";
}

// A failed recorder takes no frame again. The capture's wait for the recorder ends
// at once, and the status line holds the recorder's cause.
TEST(GameViewMovieCaptureStatusTest, TheWaitForAFailedRecorderEndsWithItsCause)
{
    Video::Tests::TestEncodeChannel encode;
    GameViewMovieCapture capture(nullptr, encode.Channel);
    std::mutex statusMutex;
    std::string status;
    capture.SetStatusCallback([&statusMutex, &status](const std::string& message) {
        std::lock_guard<std::mutex> lock(statusMutex);
        status = message;
    });
    Video::VideoWriterOptions options = MakeOptions("unused.mp4");
    options.path = "/ge_movie_capture_test_missing_dir/ge_movie_capture_status_wait.mp4";
    ASSERT_TRUE(capture.StartRecording(options, 0));
    const auto recorder = GameViewMovieCaptureTestAccess::Recorder(capture);
    ASSERT_NE(recorder, nullptr);
    SubmitOneFrame(*recorder);
    const auto openDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!recorder->GetStats().Failed && std::chrono::steady_clock::now() < openDeadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(recorder->GetStats().Failed);

    ASSERT_TRUE(GameViewMovieCaptureTestAccess::FillReadbacksUntilBackpressure(capture));
    const auto waitStart = std::chrono::steady_clock::now();
    EXPECT_FALSE(GameViewMovieCaptureTestAccess::WaitForMovieBackpressure(capture));
    EXPECT_LT(std::chrono::steady_clock::now() - waitStart, std::chrono::seconds(5));
    EXPECT_FALSE(capture.IsSessionOpen());

    recorder->WaitForFinalization();
    std::lock_guard<std::mutex> lock(statusMutex);
    EXPECT_NE(status.find("Movie capture failed"), std::string::npos) << "status: '" << status << "'";
}

// The writer's fix names its API option; the Editor names the option as the
// Movie Recorder panel shows it.
TEST(GameViewMovieCaptureStatusTest, AHardwareEncoderFailureNamesThePanelsOwnOption)
{
    namespace Prefs = GameEngine::Editor::MovieRecorderPrefs;
    const std::string text = GameViewMovieCaptureTestAccess::WithEditorEncoderAdvice(RefusedHardwareEncoderText());
    EXPECT_NE(text.find(std::string("\"") + Prefs::kEncoderModeAllowSoftwareLabel + "\""), std::string::npos) << text;
    EXPECT_EQ(text.find(Prefs::kEncoderModeAllowSoftware), std::string::npos) << text;
}

// The status line shows the text of the finish callback. A failed recording
// shows the writer's cause and the panel's own fix; a finished one its own text.
TEST(GameViewMovieCaptureStatusTest, TheStatusLineOfARefusedRecordingNamesThePanelsOwnOption)
{
    namespace Prefs = GameEngine::Editor::MovieRecorderPrefs;
    const std::string failed = GameViewMovieCaptureTestAccess::StatusAfterFinish(false, RefusedHardwareEncoderText());
    EXPECT_NE(failed.find(RefusedHardwareEncoderText()), std::string::npos) << failed;
    EXPECT_NE(failed.find(std::string("\"") + Prefs::kEncoderModeAllowSoftwareLabel + "\""), std::string::npos)
        << failed;

    const std::string finished = "Recording finished: ge_movie_capture_status_report.mp4";
    EXPECT_EQ(GameViewMovieCaptureTestAccess::StatusAfterFinish(true, finished), finished);
}

// The controller's default does not require a hardware encoder.
TEST(MovieRecorderSettingsTest, ANewRecorderAllowsTheSoftwareEncoder)
{
    namespace Prefs = GameEngine::Editor::MovieRecorderPrefs;
    EXPECT_EQ(GameEngine::Editor::MovieRecorderController::Settings{}.EncoderMode, Prefs::kEncoderModeAllowSoftware);
}
} // namespace
