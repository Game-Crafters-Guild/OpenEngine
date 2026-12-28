// GetVoiceChannelGains reads the gain at which the mixer plays a voice on each output channel. The tests
// compare it with the voice's level in the mix on the Silent output (AudioOutputProbe.h): the clip is one
// constant sample at half scale, so the level of each channel is half its gain.

#include <gtest/gtest.h>

#include "AudioHeldClipLoad.h"
#include "AudioOutputProbe.h"
#include "AudioTestTone.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "Audio/AudioSystem.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>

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
constexpr float kGainTolerance = 0.002f;
// Blocks discarded after a change, so that a block mixed before it and the gain's ramp do not count.
constexpr std::uint64_t kSettleBlocks = 4;
constexpr std::uint64_t kMeasureBlocks = 8;
constexpr auto kBlockWaitTimeout = std::chrono::seconds(3);
constexpr std::uint32_t kStereo = 2;

struct ChannelPair
{
    float Left = 0.0f;
    float Right = 0.0f;
};

Audio::PlayOptions Looping(const Audio::AudioFalloff& falloff = {})
{
    Audio::PlayOptions options{};
    options.loop = true;
    options.falloff = falloff;
    return options;
}

} // namespace

class AudioVoiceChannelGainTest : public ::testing::Test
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
            [probe = &m_Probe](const float* samples, std::uint32_t frames, std::uint32_t channels, std::uint32_t)
            { probe->OnBlock(samples, frames, channels); });
        ASSERT_TRUE(m_Probe.WaitForBlocks(1, kBlockWaitTimeout)) << "the output capture never fired";
        ASSERT_EQ(m_Probe.Channels.load(), kStereo) << "the probe cannot tell left from right";

        m_Clip = std::make_shared<AudioAsset>(GUID::Generate(), std::filesystem::path("channel-gain-constant.wav"));
        ASSERT_TRUE(m_Clip->LoadFromData(
            AudioTestSupport::MakeTestToneWav(AudioTestSupport::kTestToneFrames, /*channelCount=*/1, kHalfScaleSample)));
        m_ClipHandle = m_Audio->ResolveClip(*m_Clip);
        ASSERT_TRUE(m_ClipHandle.IsValid());
    }

    void TearDown() override
    {
        if (m_Audio)
        {
            m_Audio->SetOutputCaptureCallback(nullptr);
            m_Audio->Shutdown();
        }
    }

    // The level of each channel over kMeasureBlocks blocks mixed after the last change settled.
    ChannelPair MeasureLevel()
    {
        EXPECT_TRUE(m_Probe.WaitForBlocks(kSettleBlocks, kBlockWaitTimeout));
        m_Probe.ResetPeaks();
        EXPECT_TRUE(m_Probe.WaitForBlocks(kMeasureBlocks, kBlockWaitTimeout));
        return ChannelPair{m_Probe.LeftPeak.load(), m_Probe.RightPeak.load()};
    }

    ChannelPair ReadGains(Audio::AudioEmitterHandle voice)
    {
        std::array<float, kStereo> gains{-1.0f, -1.0f};
        EXPECT_EQ(m_Audio->GetVoiceChannelGains(voice, gains), kStereo);
        return ChannelPair{gains[0], gains[1]};
    }

    // The gains that the voice reads equal its mixed level, and the gains expected of it.
    void ExpectGainsAreTheMixedLevel(Audio::AudioEmitterHandle voice, const ChannelPair& expected)
    {
        const ChannelPair level = MeasureLevel();
        const ChannelPair gains = ReadGains(voice);
        EXPECT_NEAR(gains.Left * kClipLevel, level.Left, kGainTolerance) << "left: the read-back and the mix differ";
        EXPECT_NEAR(gains.Right * kClipLevel, level.Right, kGainTolerance) << "right: the read-back and the mix differ";
        EXPECT_NEAR(gains.Left, expected.Left, kGainTolerance);
        EXPECT_NEAR(gains.Right, expected.Right, kGainTolerance);
    }

    // Destruction order (reverse of declaration): clip, audio, assets.
    std::unique_ptr<AssetManager> m_Assets;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    AudioTestSupport::OutputProbe m_Probe;
    std::shared_ptr<AudioAsset> m_Clip;
    Audio::AudioClipHandle m_ClipHandle{};
};

// The listener stays at the world origin and faces +Z, so world +X is its right ear. Each ear's
// pan gain is max((dot(direction, ear) + 1) / 2, 0.2).
TEST_F(AudioVoiceChannelGainTest, ASpatializedVoiceReadsTheGainsOfItsMixedLevel)
{
    struct Case
    {
        const char* Name;
        Vector3 Offset;
        Audio::AudioFalloff Falloff;
        ChannelPair Expected;
    };
    const Case cases[] = {
        {"ahead, inside the minimum distance", Vector3{0.0f, 0.0f, 0.5f}, {}, {0.5f, 0.5f}},
        {"to the right, Inverse at 2 m", Vector3{2.0f, 0.0f, 0.0f}, {}, {0.1f, 0.5f}},
        {"ahead past the far distance of Linear with rolloff 1", Vector3{0.0f, 0.0f, 20.0f},
         {Audio::AudioAttenuationModel::Linear, 1.0f, 10.0f, 1.0f}, {0.0f, 0.0f}},
        {"ahead at the floor of Inverse (2, 12, 0.85)", Vector3{0.0f, 0.0f, 50.0f},
         {Audio::AudioAttenuationModel::Inverse, 2.0f, 12.0f, 0.85f}, {0.5f * 2.0f / 10.5f, 0.5f * 2.0f / 10.5f}},
        {"to the right, None at 20 m, past the far distance", Vector3{20.0f, 0.0f, 0.0f},
         {Audio::AudioAttenuationModel::None, 1.0f, 10.0f, 1.0f}, {0.2f, 1.0f}},
    };
    for (const Case& testCase : cases)
    {
        SCOPED_TRACE(testCase.Name);
        const Audio::AudioEmitterHandle voice =
            m_Audio->Play3D(m_ClipHandle, 0, WorldPosition{} + testCase.Offset, Vector3{}, Looping(testCase.Falloff));
        ASSERT_TRUE(m_Audio->IsPlaying(voice));
        ExpectGainsAreTheMixedLevel(voice, testCase.Expected);
        m_Audio->Stop(voice);
    }
}

// A 2D voice: its volume, and miniaudio's balance pan, which lowers only the side away from the pan.
TEST_F(AudioVoiceChannelGainTest, A2DVoiceReadsItsVolumeAndItsPan)
{
    Audio::PlayOptions options = Looping();
    options.volume = 0.8f;
    options.pan = 0.5f;
    const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_ClipHandle, options);
    ASSERT_TRUE(m_Audio->IsPlaying(voice));
    ExpectGainsAreTheMixedLevel(voice, {0.4f, 0.8f});
}

TEST_F(AudioVoiceChannelGainTest, SetVolumeScalesTheGainsAsItScalesTheMix)
{
    const Audio::AudioEmitterHandle voice =
        m_Audio->Play3D(m_ClipHandle, 0, WorldPosition{} + Vector3{2.0f, 0.0f, 0.0f}, Vector3{}, Looping());
    ASSERT_TRUE(m_Audio->IsPlaying(voice));
    m_Audio->SetVolume(voice, 0.25f);
    ExpectGainsAreTheMixedLevel(voice, {0.025f, 0.125f});
}

// A paused voice is heard at 0 on each channel. A stopped voice, whose handle is stale, has no
// channels. A short span gets the first channels, and the count is still the full count.
TEST_F(AudioVoiceChannelGainTest, APausedVoiceReadsZeroAndAStoppedVoiceReadsNoChannel)
{
    const Audio::AudioEmitterHandle voice =
        m_Audio->Play3D(m_ClipHandle, 0, WorldPosition{} + Vector3{0.0f, 0.0f, 0.5f}, Vector3{}, Looping());
    ASSERT_TRUE(m_Audio->IsPlaying(voice));
    MeasureLevel();
    std::array<float, 1> firstChannel{-1.0f};
    EXPECT_EQ(m_Audio->GetVoiceChannelGains(voice, firstChannel), kStereo);
    EXPECT_NEAR(firstChannel[0], 0.5f, kGainTolerance);

    m_Audio->Pause(voice);
    const ChannelPair paused = ReadGains(voice);
    EXPECT_EQ(paused.Left, 0.0f);
    EXPECT_EQ(paused.Right, 0.0f);

    m_Audio->Stop(voice);
    std::array<float, kStereo> gains{-1.0f, -1.0f};
    EXPECT_EQ(m_Audio->GetVoiceChannelGains(voice, gains), 0u);
    EXPECT_EQ(gains[0], -1.0f) << "a stale handle wrote a gain";
    EXPECT_EQ(m_Audio->GetVoiceChannelGains(Audio::AudioEmitterHandle{}, gains), 0u);
}

// A voice whose clip is still loading is not in the mixer yet: it is heard at 0 on each channel.
TEST(AudioVoiceChannelGainPending, APendingVoiceReadsZeroOnEachChannel)
{
    AudioTestSupport::HeldClipLoad heldLoad;
    ASSERT_TRUE(heldLoad.Start("audio_channel_gain_pending"));
    {
        Audio::AudioSystem audio(heldLoad.Assets());
        Audio::AudioSystemConfig config{};
        config.output = Audio::AudioOutput::Silent;
        ASSERT_TRUE(audio.Initialize(config));
        const Audio::AudioEmitterHandle voice = audio.Play2D(audio.ResolveClip(heldLoad.ClipGuid()), Looping());
        ASSERT_TRUE(audio.IsAlive(voice));
        ASSERT_FALSE(audio.IsPlaying(voice)) << "the clip's load is held, so the voice is pending";

        std::array<float, kStereo> gains{-1.0f, -1.0f};
        EXPECT_EQ(audio.GetVoiceChannelGains(voice, gains), kStereo);
        EXPECT_EQ(gains[0], 0.0f);
        EXPECT_EQ(gains[1], 0.0f);
        heldLoad.OpenGate();
    }
    heldLoad.Stop();
}
