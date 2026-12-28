// A clip in the packed game file, with no loose copy, plays as the loose clip plays: the same frames, to the end, in
// answers of bounded size, and it ends with one error line when its bytes stop. Both backends read it through
// PackedClipSource: AVFoundation through its resource loader, FFmpeg through a custom input.

#include <gtest/gtest.h>

#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/StagedAssetCook.h"
#include "Engine/Video/PackedClipSource.h"
#include "EngineLogCapture.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "ProcessThreadCount.h"
#include "ScopedShippedContent.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Video/VideoPlayer.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{
// Waits that end when the frame or the end comes. A seek near the longer clip's end decodes 86 frames of 3840 x 2160
// from its last keyframe at 4.17 s on one decoder thread: 0.4 s here, more than 5 s on a loaded machine.
constexpr float kFrameTimeoutSeconds = 30.0f;
constexpr auto kEndTimeout = std::chrono::seconds(30);
// A limit, not a wait: a cut clip fails its Load in less time.
constexpr auto kCutClipLoadLimit = std::chrono::seconds(15);
constexpr auto kPollStep = std::chrono::milliseconds(2);
constexpr std::size_t kPartBytes = std::size_t{1} << 20;
const std::string kClipEntry = "Assets/Videos/clip.mp4";

// 128 x 96 at 60 fps, 5 s; its header is at the front.
fs::path PacingClip()
{
    return TestPaths::StagedRoot() / "Engine" / "Tests" / "Fixtures" / "Video" / "playback-pacing.mp4";
}

// 1.9 MB, two parts of the packed file; its header is at the front.
fs::path LongerClip()
{
    return TestPaths::StagedRoot() / "Apps" / "Editor" / "Assets" / "Sample" / "logo.mp4";
}

// False when this build has no video decoder (the null VideoPlayer backend).
bool DecoderAvailable()
{
    Video::VideoPlayer probe;
    return probe.Load(PacingClip().string());
}

std::vector<std::uint8_t> ReadBytes(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// AVFoundation publishes a paused player's frame, after Load and after a seek; FFmpeg publishes only while it plays.
// AVFoundation's pump samples the clip and can miss a frame; FFmpeg publishes each frame that it decodes.
// AVFoundation shows no frame after a seek past the picture's end into the sound; FFmpeg shows the last frame.
#if defined(__APPLE__)
constexpr bool kPausedPlayerPublishes = true;
constexpr bool kEveryFramePublished = false;
constexpr bool kSeekPastThePictureShowsItsLastFrame = false;
#else
constexpr bool kPausedPlayerPublishes = false;
constexpr bool kEveryFramePublished = true;
constexpr bool kSeekPastThePictureShowsItsLastFrame = true;
#endif
// Slow enough that the next frame is due seconds after a test has taken the one it waits for.
constexpr float kFrameByFrameSpeed = 0.01f;
// Exact frame times of the 60 fps clip, on its keyframe at 2 s and between keyframes.
constexpr float kFrameSeekSeconds[] = {1.0f, 2.0f, 3.25f, 4.5f};
constexpr float kHalfFrameSeconds = 0.5f / 60.0f;
// Long against the time a published frame needs, short against the 1.67 s to the next frame at kFrameByFrameSpeed.
constexpr auto kAfterSeekWindow = std::chrono::milliseconds(200);
// In the last of the longer clip's 336 frames at 60 fps, which needs the clip's last bytes. The clip's length is no
// measure: its sound ends 0.03 s after its picture.
constexpr float kLastFrameSeconds = 5.59f;

// The RGBA pixels of the next frame that the player publishes; the player is paused after it.
std::vector<std::uint8_t> TakeNextFrame(Video::VideoPlayer& player, float seconds)
{
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(player.GetWidth()) * player.GetHeight() * 4);
    EXPECT_TRUE(player.WaitForFrame(kFrameTimeoutSeconds)) << "no frame at " << seconds << " s";
    player.GetFrameRGBA(pixels.data());
    player.Pause();
    player.SetPlaybackSpeed(1.0f);
    return pixels;
}

// The RGBA pixels of the clip's first frame. Take it before any seek.
std::vector<std::uint8_t> FirstFrame(Video::VideoPlayer& player)
{
    if (!kPausedPlayerPublishes)
    {
        player.SetPlaybackSpeed(kFrameByFrameSpeed);
        player.Play();
    }
    return TakeNextFrame(player, 0.0f);
}

// Seeks to `seconds` so that the player publishes the frame there and the next one seconds later. On AVFoundation,
// `seconds` is a time other than the shown frame's: a paused seek to the shown frame publishes no frame. A frame
// published before the seek and not yet taken is taken first: Seek keeps it, and a wait would return it.
void SeekFrameByFrame(Video::VideoPlayer& player, float seconds)
{
    if (kPausedPlayerPublishes)
    {
        player.AcquireFramePointer();
        player.Seek(seconds);
        return;
    }
    // At speed 0 a playing player publishes nothing, so no frame comes between the take and the seek. Play comes
    // before the seek: from a position near the clip's end it starts the clip again.
    player.SetPlaybackSpeed(0.0f);
    player.Play();
    player.AcquireFramePointer();
    player.Seek(seconds);
    player.SetPlaybackSpeed(kFrameByFrameSpeed);
}

// The RGBA pixels of the frame that the player shows after a seek to `seconds` (see SeekFrameByFrame).
std::vector<std::uint8_t> FrameAt(Video::VideoPlayer& player, float seconds)
{
    SeekFrameByFrame(player, seconds);
    return TakeNextFrame(player, seconds);
}

// Plays without a loop to the end, acquiring each frame it sees. False when the clip does not end in kEndTimeout.
bool PlayToTheEnd(Video::VideoPlayer& player)
{
    player.SetLoop(false);
    player.Play();
    const auto deadline = std::chrono::steady_clock::now() + kEndTimeout;
    while (player.IsPlaying())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        if (player.PollNewFrame())
            player.AcquireFramePointer();
        std::this_thread::sleep_for(kPollStep);
    }
    return true;
}
} // namespace

class VideoPlayerPackedClipTest : public ::testing::Test
{
  protected:
    void SetUp() override { Video::WatchPackedClipReadsForTests(&Reads); }
    void TearDown() override { Video::WatchPackedClipReadsForTests(nullptr); }

    // Writes `clip` into a packed file after another file, so that its bytes do not start at offset 0, and mounts it
    // as a shipped game mounts its content. The clip has no loose copy. Skips when this build has no decoder.
    void ShipClip(const fs::path& clip)
    {
        ASSERT_TRUE(fs::exists(clip)) << "staged fixture missing: " << clip.string();
        if (!DecoderAvailable())
            GTEST_SKIP() << "video decode unavailable in this build (null VideoPlayer backend)";
        ClipBytes = ReadBytes(clip);
        fs::create_directories(Game);
        FileSystem::ContentArchiveWriter writer;
        writer.Add("Assets/A/first.bin", {std::vector<std::uint8_t>(4099, 7)});
        // Stored as is, as the export stores a clip.
        writer.AddFromSource(kClipEntry, clip, {{0, ClipBytes.size()}}, FileSystem::AddStorage::AsIs);
        std::string error;
        ASSERT_TRUE(writer.Write(ArchiveFile, error)) << error;
        Shipped.emplace(ArchiveFile, Game);
        ASSERT_FALSE(fs::exists(PackedClip()));
    }

    // Where the clip's first part starts in the packed file.
    std::size_t ClipOffset() const
    {
        const std::vector<std::uint8_t> archive = ReadBytes(ArchiveFile);
        const auto found = std::search(archive.begin(), archive.end(), ClipBytes.begin(), ClipBytes.begin() + 4096);
        EXPECT_NE(found, archive.end()) << "the clip's first part is not stored as is";
        return static_cast<std::size_t>(found - archive.begin());
    }

    // Cuts the packed file under the mounted content: a read of the clip past `clipBytes` fails.
    void CutClipAfter(std::size_t clipBytes)
    {
        const std::size_t offset = ClipOffset();
        ASSERT_GT(offset, 0u);
        fs::resize_file(ArchiveFile, offset + clipBytes);
    }

    std::string PackedClip() const { return PathToUtf8(Game / kClipEntry); }

    TestUtils::ScopedTempDir TemporaryDirectory{TestUtils::MakeUniqueTempDirectory("packed_clip")};
    const fs::path Game = TemporaryDirectory.Path() / "Game";
    const fs::path ArchiveFile = TemporaryDirectory.Path() / "Content.gepak";
    std::vector<std::uint8_t> ClipBytes;
    std::optional<FileSystem::ScopedShippedContent> Shipped;
    // Declared before the players: they count into it until they unload.
    Video::PackedClipReadCounts Reads;
    // Declared last: each player unloads before the content is unmounted.
    Video::VideoPlayer Loose;
    Video::VideoPlayer Packed;
};

// The packed clip has the loose clip's size and length, and shows the same pixels first and after exact seeks.
TEST_F(VideoPlayerPackedClipTest, APackedClipShowsTheLooseClipsFrames)
{
    ShipClip(PacingClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    ASSERT_TRUE(Loose.Load(PacingClip().string()));
    ASSERT_TRUE(Packed.Load(PackedClip())) << "the clip in the packed file does not load";
    EXPECT_EQ(Packed.GetWidth(), 128);
    EXPECT_EQ(Packed.GetHeight(), 96);
    EXPECT_FLOAT_EQ(Packed.GetDuration(), Loose.GetDuration());
    EXPECT_NEAR(Packed.GetDuration(), 5.0f, 0.05f);
    EXPECT_TRUE(FirstFrame(Packed) == FirstFrame(Loose)) << "the first frames differ";
    for (const float seconds : kFrameSeekSeconds)
        EXPECT_TRUE(FrameAt(Packed, seconds) == FrameAt(Loose, seconds)) << "the frames at " << seconds << " s differ";
}

// A seek onto a frame's own time publishes that frame alone: the frame before it is over at the asked time.
TEST_F(VideoPlayerPackedClipTest, ASeekOntoAFramesTimePublishesThatFrameAlone)
{
    ShipClip(PacingClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    ASSERT_TRUE(Loose.Load(PacingClip().string()));
    ASSERT_TRUE(Packed.Load(PackedClip()));
    for (Video::VideoPlayer* player : {&Loose, &Packed})
    {
        for (const float seconds : kFrameSeekSeconds)
        {
            const uint64_t before = player->GetPublishedFrameCount();
            SeekFrameByFrame(*player, seconds);
            ASSERT_TRUE(player->WaitForFrame(kFrameTimeoutSeconds)) << "no frame at " << seconds << " s";
            std::this_thread::sleep_for(kAfterSeekWindow);
            EXPECT_EQ(player->GetPublishedFrameCount() - before, 1u) << "frames published by the seek to " << seconds;
            EXPECT_NEAR(player->GetCurrentTime(), seconds, kHalfFrameSeconds);
            player->Pause();
            player->SetPlaybackSpeed(1.0f);
        }
    }
}

// A seek to the clip's length shows its last frame, also when the sound runs on past the picture.
TEST_F(VideoPlayerPackedClipTest, ASeekToTheEndShowsTheLastFrame)
{
    if (!kSeekPastThePictureShowsItsLastFrame)
        GTEST_SKIP() << "AVFoundation shows no frame after a seek past the picture's end";
    ShipClip(LongerClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    ASSERT_TRUE(Loose.Load(LongerClip().string()));
    ASSERT_TRUE(Packed.Load(PackedClip()));
    // A looping player starts again right after its last frame and publishes the first frame over it.
    Loose.SetLoop(false);
    Packed.SetLoop(false);
    const std::vector<std::uint8_t> lastFrame = FrameAt(Loose, kLastFrameSeconds);
    EXPECT_TRUE(FrameAt(Packed, Packed.GetDuration()) == lastFrame) << "a seek to " << Packed.GetDuration() << " s";
}

// Played to the end, the packed clip publishes as many frames as the loose clip. The frames that the polling caller
// drops depend on the machine's load, so they are not compared.
TEST_F(VideoPlayerPackedClipTest, APackedClipPlaysToTheEndAsTheLooseClipDoes)
{
    ShipClip(PacingClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    ASSERT_TRUE(Loose.Load(PacingClip().string()));
    ASSERT_TRUE(Packed.Load(PackedClip()));
    ASSERT_TRUE(PlayToTheEnd(Loose));
    ASSERT_TRUE(PlayToTheEnd(Packed)) << "the packed clip does not end";
    const uint64_t packed = Packed.GetPublishedFrameCount();
    const uint64_t loose = Loose.GetPublishedFrameCount();
    if (kEveryFramePublished)
        EXPECT_EQ(packed, loose);
    else
        EXPECT_TRUE(packed * 10 >= loose * 9 && packed * 9 <= loose * 10)
            << "published: packed " << packed << ", loose " << loose;
}

// A looping packed clip shows the loose clip's last frame, plays past its end and shows its first frame again.
TEST_F(VideoPlayerPackedClipTest, ALoopingPackedClipShowsItsLastThenItsFirstFrameAgain)
{
    ShipClip(LongerClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    ASSERT_TRUE(Loose.Load(LongerClip().string()));
    ASSERT_TRUE(Packed.Load(PackedClip()));
    // A looping player starts again right after its last frame and publishes the first frame over it.
    Loose.SetLoop(false);
    Packed.SetLoop(false);
    const std::vector<std::uint8_t> firstFrame = FirstFrame(Loose);
    const std::vector<std::uint8_t> lastFrame = FrameAt(Loose, kLastFrameSeconds);
    ASSERT_FALSE(lastFrame == firstFrame) << "the clip's last frame equals its first: the test cannot tell them apart";
    EXPECT_TRUE(FrameAt(Packed, kLastFrameSeconds) == lastFrame) << "the last frames differ";
    constexpr float kTailSeconds = 0.25f;
    const float seekSeconds =
        kPausedPlayerPublishes ? std::max(0.0f, Packed.GetDuration() - kTailSeconds) : kLastFrameSeconds;
    Packed.SetLoop(true);
    if (kPausedPlayerPublishes)
    {
        Packed.Seek(seekSeconds);
        Packed.Play();
    }
    else
    {
        // The last frame publishes at once and the clip starts again at once. Its first frame then stays for 1.67 s.
        SeekFrameByFrame(Packed, seekSeconds);
    }
    // The clock lies one tail or more below the seek target only after the restart.
    std::vector<std::uint8_t> pixels(firstFrame.size());
    bool shownAgain = false;
    const auto deadline = std::chrono::steady_clock::now() + kEndTimeout;
    while (!shownAgain && std::chrono::steady_clock::now() < deadline)
    {
        if (Packed.PollNewFrame())
        {
            Packed.GetFrameRGBA(pixels.data());
            shownAgain = Packed.GetCurrentTime() < seekSeconds - kTailSeconds && pixels == firstFrame;
        }
        std::this_thread::sleep_for(kPollStep);
    }
    EXPECT_TRUE(shownAgain) << "the looping clip did not show its first frame again after its end";
}

// A request of the decoder gets at most 1 MiB, on the clip's own queue, and the clip is not read many times over.
TEST_F(VideoPlayerPackedClipTest, APackedClipIsAnsweredInBoundedRequests)
{
    ShipClip(LongerClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    ASSERT_TRUE(Packed.Load(PackedClip()));
    Packed.Play();
    std::this_thread::sleep_for(std::chrono::seconds(1));
    Packed.Unload();
    EXPECT_GT(Reads.LargestAnswer.load(), 0u);
    EXPECT_LE(Reads.LargestAnswer.load(), kPartBytes) << "one request got more than 1 MiB";
    EXPECT_LE(Reads.BytesRead.load(), 2 * ClipBytes.size()) << "the clip was read more than twice over";
    EXPECT_EQ(Reads.OffQueueRequests.load(), 0u) << "a request came on a queue that is not the clip's own";
}

// A request cancelled between two blocks reads no further block.
TEST_F(VideoPlayerPackedClipTest, AnAnswerStopsAtTheBlockAfterACancel)
{
    ShipClip(LongerClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    const auto source = Video::PackedClipSource::OpenIfPacked(PackedClip());
    ASSERT_NE(source, nullptr);
    constexpr std::size_t kBlockBytes = 256 * 1024;
    std::vector<std::uint8_t> block(kBlockBytes);
    int blocksGiven = 0;
    const int64 given = source->ReadInBlocks(
        0, 4 * kBlockBytes, block, [&] { return blocksGiven < 1; },
        [&](const std::uint8_t* bytes, std::uint64_t count) {
            ++blocksGiven;
            EXPECT_TRUE(std::equal(bytes, bytes + count, ClipBytes.begin()));
        });
    EXPECT_EQ(given, static_cast<int64>(kBlockBytes));
    EXPECT_EQ(blocksGiven, 1);
    EXPECT_EQ(Reads.BytesRead.load(), kBlockBytes) << "a block was read after the cancel";
}

// A clip whose bytes stop in the middle ends within a time limit, also as a looping clip, with one error line that
// names it. A second Play reads nothing and adds no line.
TEST_F(VideoPlayerPackedClipTest, APackedClipWhoseReadFailsInTheMiddleEndsWithOneLine)
{
    ShipClip(LongerClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    CutClipAfter(kPartBytes + kPartBytes / 16);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(Packed.Load(PackedClip())) << "the clip's first part is whole";
        Packed.Play();
        const auto deadline = std::chrono::steady_clock::now() + kEndTimeout;
        while (Packed.IsPlaying() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        EXPECT_FALSE(Packed.IsPlaying()) << "the clip did not end when its read failed";
        Packed.Play();
        std::this_thread::sleep_for(std::chrono::seconds(1));
        Logger::Log::Flush();
    }
    const auto naming = std::ranges::count_if(lines, [](const std::string& line) {
        return line.find(kClipEntry) != std::string::npos;
    });
    EXPECT_EQ(naming, 1) << "the error lines that name the clip: " << naming;
}

// A clip cut inside its first part does not load, and does not hang.
TEST_F(VideoPlayerPackedClipTest, APackedClipCutAtTheStartDoesNotLoad)
{
    ShipClip(PacingClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    CutClipAfter(1000);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(Packed.Load(PackedClip()));
    EXPECT_LT(std::chrono::steady_clock::now() - start, kCutClipLoadLimit) << "Load waited on the cut clip";
}

// Unloaded while it plays, 20 times, and once destroyed while it plays, a packed clip leaves no source behind and no
// thread that grows with the count.
TEST_F(VideoPlayerPackedClipTest, UnloadWhileAPackedClipPlaysLeavesNoSource)
{
    ShipClip(PacingClip());
    if (IsSkipped() || HasFatalFailure())
        return;
    const int64_t before = Reads.LiveSources.load();
    std::size_t threadsAfterFirst = 0;
    for (int round = 0; round < 20; ++round)
    {
        ASSERT_TRUE(Packed.Load(PackedClip())) << "round " << round;
        Packed.Play();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Packed.Unload();
        if (round == 0)
            threadsAfterFirst = TestUtils::CountProcessThreads();
    }
    EXPECT_EQ(Reads.LiveSources.load(), before) << "a source outlives its Unload";
    {
        Video::VideoPlayer destroyed;
        ASSERT_TRUE(destroyed.Load(PackedClip()));
        destroyed.Play();
    }
    EXPECT_EQ(Reads.LiveSources.load(), before) << "a source outlives its player";
    EXPECT_LE(TestUtils::CountProcessThreads(), threadsAfterFirst + 16) << "the threads grow with the loads";
}

// A clip that the export packed plays from the mounted packed file at the path that VideoTextureSystem gives Load.
TEST_F(VideoPlayerPackedClipTest, AClipThatTheExportPackedPlaysFromTheMountedFile)
{
    if (!DecoderAvailable())
        GTEST_SKIP() << "video decode unavailable in this build (null VideoPlayer backend)";
    const fs::path install = TemporaryDirectory.Path() / "Install";
    fs::create_directories((install / kClipEntry).parent_path());
    fs::copy_file(PacingClip(), install / kClipEntry);
    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = GUID("6d1f0000-0000-4000-8000-000000000001");
    entry.type = AssetType::Video;
    entry.sourcePath = install / kClipEntry;
    entry.outputPath = kClipEntry;
    manifest.entries.push_back(entry);
    std::string error;
    ASSERT_TRUE(PackStagedContent(install, manifest, {}, {}, error)) << error;
    ASSERT_FALSE(fs::exists(install / kClipEntry)) << "the export left the clip loose";

    Shipped.emplace(install / FileSystem::kContentArchiveFileName, install);
    ASSERT_TRUE(Loose.Load(PacingClip().string()));
    ASSERT_TRUE(Packed.Load(PathToNativeUtf8(install / kClipEntry))) << "the exported clip does not load";
    EXPECT_TRUE(FrameAt(Packed, 1.0f) == FrameAt(Loose, 1.0f)) << "the frames at 1 s differ";
    EXPECT_TRUE(PlayToTheEnd(Packed)) << "the exported clip does not end";
}
