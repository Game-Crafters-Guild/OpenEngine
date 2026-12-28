// A volume set each frame, a volume step and a moving voice change the level with no step and no
// overshoot. The tests record the Silent output's mix (StereoRecorder.h); the clip is one constant
// sample at half scale, so the level of each channel is half the voice's gain on it.

#include <gtest/gtest.h>

#include "AudioTestTone.h"
#include "StereoRecorder.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "Audio/AudioSystem.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using GameEngine::AssetManager;
using GameEngine::AudioAsset;
using GameEngine::GUID;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
namespace Audio = GameEngine::Audio;

namespace
{

constexpr std::int16_t kHalfScaleSample = 16384;
constexpr float kClipLevel = 0.5f;
constexpr float kDt = 0.016f;
constexpr auto kFrameTime = std::chrono::milliseconds(16);
// Four seconds at the mix rate of 48 kHz.
constexpr std::size_t kRecorderCapacityFrames = 48000 * 4;
// Frames mixed after a voice starts or a change, before the level counts as settled: 8 blocks.
constexpr std::uint64_t kSettleFrames = 4096;
// A block of the mix (AudioSystemConfig::mixBufferSizeFrames).
constexpr std::size_t kBlockFrames = 512;
constexpr auto kSettleTimeout = std::chrono::seconds(3);
// A ramp of 8 ms (384 samples at 48 kHz) moves the level by 1/384 of a change in each sample. This
// part allows 19 changes in one block; a change with no ramp steps by all of it.
constexpr float kLargestStepPart = 0.05f;
// The level is a float product: a ramp that ends exactly at its target can still differ by this.
constexpr float kLevelTolerance = 1.0e-5f;

Audio::PlayOptions Looping(const Audio::AudioFalloff& falloff = {})
{
    Audio::PlayOptions options{};
    options.loop = true;
    options.falloff = falloff;
    return options;
}

// The listener stays at the world origin and faces +Z, so world +X is its right ear.
WorldPosition OneMeterAheadAt(float offsetX)
{
    return WorldPosition{} + Vector3{offsetX, 0.0f, 1.0f};
}

float LargestAdjacentStep(const std::vector<float>& samples)
{
    float largest = 0.0f;
    for (std::size_t sample = 1; sample < samples.size(); ++sample)
        largest = std::max(largest, std::fabs(samples[sample] - samples[sample - 1]));
    return largest;
}

// The largest change of the level across one block of the mix: the change that a step would make.
float LargestChangeOverABlock(const std::vector<float>& samples)
{
    float largest = 0.0f;
    for (std::size_t sample = kBlockFrames; sample < samples.size(); ++sample)
        largest = std::max(largest, std::fabs(samples[sample] - samples[sample - kBlockFrames]));
    return largest;
}

// The largest amount by which the level moves against `direction` (+1 rising, -1 falling).
float LargestMoveAgainst(const std::vector<float>& samples, float direction)
{
    float largest = 0.0f;
    for (std::size_t sample = 1; sample < samples.size(); ++sample)
        largest = std::max(largest, -direction * (samples[sample] - samples[sample - 1]));
    return largest;
}

} // namespace

class AudioGainRampTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Assets = std::make_unique<AssetManager>();
        m_Audio = std::make_unique<Audio::AudioSystem>(*m_Assets);
        Audio::AudioSystemConfig config{};
        config.maxVoices = 8;
        config.output = Audio::AudioOutput::Silent;
        ASSERT_TRUE(m_Audio->Initialize(config)) << "the audio system did not initialize on the Silent output";
        m_Audio->SetOutputCaptureCallback(
            [recorder = &m_Recorder](const float* samples, std::uint32_t frames, std::uint32_t channels, std::uint32_t)
            { recorder->OnBlock(samples, frames, channels); });
        m_MonoClip = MakeConstantClip(1);
        m_StereoClip = MakeConstantClip(2);
    }

    void TearDown() override
    {
        if (m_Audio)
        {
            m_Audio->SetOutputCaptureCallback(nullptr);
            m_Audio->Shutdown();
        }
    }

    Audio::AudioClipHandle MakeConstantClip(std::uint16_t channelCount)
    {
        auto asset = std::make_shared<AudioAsset>(GUID::Generate(), std::filesystem::path("gain-ramp-constant.wav"));
        EXPECT_TRUE(asset->LoadFromData(
            AudioTestSupport::MakeTestToneWav(AudioTestSupport::kTestToneFrames, channelCount, kHalfScaleSample)));
        m_ClipAssets.push_back(asset);
        return m_Audio->ResolveClip(*asset);
    }

    // Updates the audio system each frame until `frames` more frames are mixed.
    bool MixFrames(std::uint64_t frames)
    {
        const std::uint64_t target = m_Recorder.FramesSeen() + frames;
        const auto deadline = std::chrono::steady_clock::now() + kSettleTimeout;
        while (m_Recorder.FramesSeen() < target)
        {
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            m_Audio->Update(kDt);
            std::this_thread::sleep_for(kFrameTime);
        }
        return true;
    }

    // Records the mix while `frameStep` runs once for each of `frames` game frames.
    AudioTestSupport::StereoRecorder::Recording RecordFrames(int frames, const std::function<void(int)>& frameStep)
    {
        m_Recorder.Start();
        for (int frame = 1; frame <= frames; ++frame)
        {
            frameStep(frame);
            m_Audio->Update(kDt);
            std::this_thread::sleep_for(kFrameTime);
        }
        return m_Recorder.Stop();
    }

    // Records the mix while the voice moves along +X from `startX` to `endX`, one step each frame.
    AudioTestSupport::StereoRecorder::Recording RecordMove(Audio::AudioEmitterHandle voice, float startX, float endX,
                                                           float metersPerFrame)
    {
        const int frames = static_cast<int>(std::lround((endX - startX) / metersPerFrame));
        return RecordFrames(frames, [this, voice, startX, metersPerFrame](int frame)
            { m_Audio->SetEmitter3D(voice, 0, OneMeterAheadAt(startX + metersPerFrame * frame), Vector3{}); });
    }

    // Destruction order (reverse of declaration): clips, audio, assets.
    std::unique_ptr<AssetManager> m_Assets;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    AudioTestSupport::StereoRecorder m_Recorder{kRecorderCapacityFrames};
    std::vector<std::shared_ptr<AudioAsset>> m_ClipAssets;
    Audio::AudioClipHandle m_MonoClip{};
    Audio::AudioClipHandle m_StereoClip{};
};

// A game fades a looping voice by one SetVolume each frame. A step of the whole frame's change
// between two adjacent samples is a click at each frame.
TEST_F(AudioGainRampTest, AVolumeFadeOfOneSetVolumeEachFrameHasNoStep)
{
    constexpr int kFadeFrames = 60;
    struct VoiceKind
    {
        const char* Name;
        bool Spatialized;
        float Level;
    };
    for (const VoiceKind kind : {VoiceKind{"2D", false, kClipLevel}, VoiceKind{"3D, 0.5 m ahead", true, kClipLevel * 0.5f}})
    {
        SCOPED_TRACE(kind.Name);
        const Audio::AudioEmitterHandle voice =
            kind.Spatialized
                ? m_Audio->Play3D(m_MonoClip, 0, WorldPosition{} + Vector3{0.0f, 0.0f, 0.5f}, Vector3{}, Looping())
                : m_Audio->Play2D(m_MonoClip, Looping());
        ASSERT_TRUE(m_Audio->IsPlaying(voice));
        ASSERT_TRUE(MixFrames(kSettleFrames));

        const auto recording = RecordFrames(kFadeFrames,
            [this, voice](int frame) { m_Audio->SetVolume(voice, 1.0f - static_cast<float>(frame) / kFadeFrames); });
        m_Audio->Stop(voice);

        ASSERT_GT(recording.Left.size(), 2 * kBlockFrames);
        const float frameChange = kind.Level / kFadeFrames;
        const float largestStep = LargestAdjacentStep(recording.Left);
        RecordProperty(std::string("LargestStepOverFrameChange ") + kind.Name, std::to_string(largestStep / frameChange));
        EXPECT_LT(largestStep, kLargestStepPart * frameChange)
            << "the fade steps by " << largestStep << " between two samples; one frame changes the level by " << frameChange;
    }
}

// One SetVolume moves the level to the new volume along a ramp: no sample passes the new level,
// and the level then stays at it. A stereo clip takes the library's two-channel path.
TEST_F(AudioGainRampTest, AVolumeStepRampsToTheNewVolumeWithNoOvershoot)
{
    constexpr float kLowVolume = 0.25f;
    struct ClipKind
    {
        const char* Name;
        Audio::AudioClipHandle Clip;
    };
    for (const ClipKind kind : {ClipKind{"mono clip", m_MonoClip}, ClipKind{"stereo clip", m_StereoClip}})
    {
        const Audio::AudioEmitterHandle voice = m_Audio->Play2D(kind.Clip, Looping());
        ASSERT_TRUE(m_Audio->IsPlaying(voice));
        ASSERT_TRUE(MixFrames(kSettleFrames));
        for (const float newVolume : {kLowVolume, 1.0f})
        {
            SCOPED_TRACE(std::string(kind.Name) + ", to volume " + std::to_string(newVolume));
            m_Recorder.Start();
            m_Audio->SetVolume(voice, newVolume);
            ASSERT_TRUE(MixFrames(kSettleFrames));
            const auto recording = m_Recorder.Stop();
            ASSERT_GT(recording.Left.size(), kBlockFrames);

            const float change = kClipLevel * (1.0f - kLowVolume);
            for (const std::vector<float>* channel : {&recording.Left, &recording.Right})
            {
                const auto [lowest, highest] = std::minmax_element(channel->begin(), channel->end());
                EXPECT_GE(*lowest, kClipLevel * kLowVolume - kLevelTolerance) << "the level fell below the low volume";
                EXPECT_LE(*highest, kClipLevel + kLevelTolerance) << "the level rose above the full volume";
                EXPECT_NEAR(channel->back(), kClipLevel * newVolume, kLevelTolerance) << "the level did not settle";
                const float largestStep = LargestAdjacentStep(*channel);
                RecordProperty(std::string("LargestStepOverChange ") + kind.Name + " to " + std::to_string(newVolume),
                               std::to_string(largestStep / change));
                EXPECT_LT(largestStep, kLargestStepPart * change) << "the volume steps by " << largestStep;
            }
        }
        m_Audio->Stop(voice);
    }
}

// A volume change takes the documented 8 ms: 384 samples at the mix rate of 48 kHz.
TEST_F(AudioGainRampTest, AVolumeChangeRampsOver8Milliseconds)
{
    constexpr std::size_t kRampFrames = 384;
    constexpr float kFractionTolerance = 0.01f;
    const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_MonoClip, Looping());
    ASSERT_TRUE(m_Audio->IsPlaying(voice));
    ASSERT_TRUE(MixFrames(kSettleFrames));
    m_Recorder.Start();
    m_Audio->SetVolume(voice, 0.0f);
    ASSERT_TRUE(MixFrames(kSettleFrames));
    const std::vector<float> level = m_Recorder.Stop().Left;
    m_Audio->Stop(voice);

    // A linear ramp: the first moved sample holds 1/384 of the change, 191 later half, 383 later all.
    const auto firstMoved = std::find_if(level.begin(), level.end(),
                                         [](float sample) { return sample < kClipLevel - kLevelTolerance; });
    ASSERT_NE(firstMoved, level.end()) << "the level never moved";
    const auto start = static_cast<std::size_t>(firstMoved - level.begin());
    ASSERT_LT(start + kRampFrames, level.size());
    const float halfwayFraction = 1.0f - level[start + kRampFrames / 2 - 1] / kClipLevel;
    RecordProperty("FractionAtHalfTheRamp", std::to_string(halfwayFraction));
    EXPECT_NEAR(halfwayFraction, 0.5f, kFractionTolerance) << "the ramp is not 8 ms long";
    EXPECT_NEAR(level[start + kRampFrames - 1], 0.0f, kLevelTolerance) << "the ramp did not end after 8 ms";
}

// A voice moves past the listener at a steady speed, 1 m ahead of it, and the spatializer changes
// its distance and pan gain in each block. On the near side the right ear's gain only rises, on the
// far side the left ear's gain only falls: the level must follow with no step and no overshoot.
TEST_F(AudioGainRampTest, AVoiceMovingPastTheListenerChangesItsLevelWithNoStepOrOvershoot)
{
    constexpr float kHalfPath = 6.0f;
    constexpr float kMetersPerFrame = 0.1f;
    constexpr float kUnrecordedHalfWidth = 1.0f;
    const Audio::AudioFalloff falloff{Audio::AudioAttenuationModel::Linear, 1.0f, 10.0f, 1.0f};
    const Audio::AudioEmitterHandle voice =
        m_Audio->Play3D(m_MonoClip, 0, OneMeterAheadAt(-kHalfPath), Vector3{}, Looping(falloff));
    ASSERT_TRUE(m_Audio->IsPlaying(voice));
    ASSERT_TRUE(MixFrames(kSettleFrames));

    const auto nearSide = RecordMove(voice, -kHalfPath, -kUnrecordedHalfWidth, kMetersPerFrame);
    RecordMove(voice, -kUnrecordedHalfWidth, kUnrecordedHalfWidth, kMetersPerFrame);
    const auto farSide = RecordMove(voice, kUnrecordedHalfWidth, kHalfPath, kMetersPerFrame);
    m_Audio->Stop(voice);

    struct Segment
    {
        const char* Name;
        const std::vector<float>& Samples;
        float Direction;
    };
    for (const Segment segment : {Segment{"near side, right ear rises", nearSide.Right, 1.0f},
                                  Segment{"far side, left ear falls", farSide.Left, -1.0f}})
    {
        SCOPED_TRACE(segment.Name);
        ASSERT_GT(segment.Samples.size(), 4 * kBlockFrames);
        const float blockChange = LargestChangeOverABlock(segment.Samples);
        ASSERT_GT(blockChange, 0.0f) << "the level did not change as the voice moved";
        const float largestStep = LargestAdjacentStep(segment.Samples);
        RecordProperty(std::string("LargestStepOverBlockChange ") + segment.Name, std::to_string(largestStep / blockChange));
        EXPECT_LT(largestStep, kLargestStepPart * blockChange)
            << "the level steps by " << largestStep << " between two samples; one block changes it by " << blockChange;
        EXPECT_LT(LargestMoveAgainst(segment.Samples, segment.Direction), kLevelTolerance)
            << "the level moved against its curve: an overshoot";
    }
}
