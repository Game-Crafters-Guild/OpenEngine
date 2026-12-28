// The Silent output keeps every voice behavior of the Device output and opens no device.
// Both outputs run one case: a voice starts, plays, ends and is reaped on the device clock.
// Voices play at volume 0, except in the Silent-only case.

#include "AudioTestTone.h"
#include "EngineLogCapture.h"
#include "TestEnvVar.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "Audio/AudioSystem.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::AssetManager;
using GameEngine::AudioAsset;
using GameEngine::GUID;
namespace Audio = GameEngine::Audio;

namespace
{

constexpr float kDt = 0.016f;
// The tone is 0.5 s; a voice is reaped, and a meter rises, well inside this.
constexpr std::chrono::seconds kTimeout{5};
constexpr std::string_view kCaptureProbe = "AudioOutputTests log-capture probe";

struct EnvironmentInitResult
{
    bool Initialized = false;
    std::vector<std::string> Lines;
};

bool RunAsksForSilentAudio()
{
    const char* value = std::getenv("GE_AUDIO_OUTPUT");
    if (!value || value[0] == '\0')
        return false;
    return GameEngine::EqualsIgnoreCase(GameEngine::TrimWhitespaceView(value), "silent");
}

EnvironmentInitResult InitializeWithEnvironment(Audio::AudioOutput configured,
                                                std::string_view environmentValue)
{
    EnvironmentInitResult result;
    const GameEngine::Testing::ScopedEnvVar environment("GE_AUDIO_OUTPUT", environmentValue);
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&result.Lines, Logger::LogLevel::Info);
        Logger::Log::Info("{}", kCaptureProbe);
        Logger::Log::Flush();
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, kCaptureProbe), 1u)
            << "the log capture is not receiving Info-level engine lines";
        capture.Clear();

        AssetManager assets;
        Audio::AudioSystem audio(assets);
        Audio::AudioSystemConfig config{};
        config.output = configured;
        result.Initialized = audio.Initialize(config);
        Logger::Log::Flush();
    }
    return result;
}

} // namespace

class AudioOutputHarness : public ::testing::Test
{
protected:
    void Start(Audio::AudioOutput output)
    {
        m_LogLines.clear();
        m_LogCapture.emplace(&m_LogLines, Logger::LogLevel::Info);
        m_Assets = std::make_unique<AssetManager>();
        m_Audio = std::make_unique<Audio::AudioSystem>(*m_Assets);

        Audio::AudioSystemConfig config{};
        config.output = output;
        ASSERT_TRUE(m_Audio->Initialize(config));

        m_Clip = std::make_shared<AudioAsset>(GUID::Generate(), std::filesystem::path("audio-output-test-tone.wav"));
        ASSERT_TRUE(m_Clip->LoadFromData(AudioTestSupport::MakeTestToneWav()));
        m_ClipHandle = m_Audio->ResolveClip(*m_Clip);
        ASSERT_TRUE(m_ClipHandle.IsValid());

        m_Audio->SetOutputCaptureCallback([this](const float*, std::uint32_t frameCount, std::uint32_t, std::uint32_t)
                                          { m_CapturedFrames.fetch_add(frameCount, std::memory_order_relaxed); });
    }

    void TearDown() override
    {
        if (m_Audio)
            m_Audio->SetOutputCaptureCallback(nullptr);
        m_Audio.reset();
        m_Clip.reset();
        m_Assets.reset();
        m_LogCapture.reset();
    }

    bool LogContains(std::string_view needle) const
    {
        Logger::Log::Flush();
        return GameEngine::TestLog::CountLinesContaining(m_LogLines, needle) > 0u;
    }

    // Steps the system at the frame cadence until `done` holds; false on timeout.
    template <typename Predicate>
    bool UpdateUntil(Predicate done)
    {
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (!done())
        {
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            m_Audio->Update(kDt);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        return true;
    }

    // Waits, with no update, until `frames` more frames are mixed; false on timeout.
    bool WaitForCapturedFrames(std::uint64_t frames) const
    {
        const std::uint64_t target = m_CapturedFrames.load(std::memory_order_relaxed) + frames;
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (m_CapturedFrames.load(std::memory_order_relaxed) < target)
        {
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    // Declared before m_LogCapture so the sink tears down before the vector it writes into.
    std::vector<std::string> m_LogLines;
    std::optional<GameEngine::TestLog::ScopedEngineLogCapture> m_LogCapture;
    std::unique_ptr<AssetManager> m_Assets;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    std::shared_ptr<AudioAsset> m_Clip;
    Audio::AudioClipHandle m_ClipHandle;
    std::atomic<std::uint64_t> m_CapturedFrames{0};
};

class AudioOutputTest : public AudioOutputHarness, public ::testing::WithParamInterface<Audio::AudioOutput>
{
protected:
    void SetUp() override { Start(GetParam()); }
};

TEST_P(AudioOutputTest, AVoiceStartsPlaysToItsEndAndIsReaped)
{
    Audio::PlayOptions options{};
    options.volume = 0.0f;
    const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_ClipHandle, options);
    ASSERT_TRUE(voice.IsValid());
    EXPECT_TRUE(m_Audio->IsAlive(voice));

    m_Audio->Update(kDt);
    EXPECT_TRUE(m_Audio->IsPlaying(voice));
    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 1u);

    EXPECT_TRUE(UpdateUntil([this, voice] { return !m_Audio->IsAlive(voice); })) << "the voice never reached its end";
    EXPECT_FALSE(m_Audio->IsPlaying(voice));
    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 0u);
    EXPECT_GT(m_CapturedFrames.load(std::memory_order_relaxed), 0u) << "the output callback never ran";
}

INSTANTIATE_TEST_SUITE_P(BothOutputs, AudioOutputTest,
                         ::testing::Values(Audio::AudioOutput::Device, Audio::AudioOutput::Silent),
                         [](const ::testing::TestParamInfo<Audio::AudioOutput>& info)
                         { return info.param == Audio::AudioOutput::Silent ? "Silent" : "Device"; });

class SilentAudioOutputTest : public AudioOutputHarness
{
protected:
    void SetUp() override { Start(Audio::AudioOutput::Silent); }
};

// The null backend is the proof that no device was opened. It is asserted before
// the full-volume voice starts, so a regression to the device fails without a sound.
TEST_F(SilentAudioOutputTest, MixesOnTheNullBackendAndTheMeterReadsTheSignal)
{
    ASSERT_TRUE(LogContains("Miniaudio backend initialized (backend=Null"));

    Audio::PlayOptions options{};
    options.loop = true;
    options.bus = 2; // SFX: the master meter is then fed only by the mixed signal
    const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_ClipHandle, options);
    ASSERT_TRUE(voice.IsValid());

    EXPECT_TRUE(UpdateUntil([this] { return m_Audio->GetBusMeterLevel(0) > 0.0f; }))
        << "the master meter never saw the mixed signal";
    m_Audio->Stop(voice);
}

// Only the mixed signal moves a bus meter: a bus volume change and the start of a voice of a silent
// clip leave the meters at 0. The tone on the same bus then raises its meter.
TEST_F(SilentAudioOutputTest, ABusMeterReadsOnlyTheSignalOfItsBus)
{
    constexpr Audio::AudioBusId kMasterBus = 0;
    constexpr Audio::AudioBusId kSfxBus = 2;
    constexpr std::uint64_t kSilentFrames = 4096;
    m_Audio->SetBusVolume(kSfxBus, 0.7f);
    m_Audio->SetBusVolume(kMasterBus, 0.9f);
    EXPECT_EQ(m_Audio->GetBusMeterLevel(kSfxBus), 0.0f) << "a bus volume change raised the bus meter";
    EXPECT_EQ(m_Audio->GetBusMeterLevel(kMasterBus), 0.0f) << "a bus volume change raised the master meter";

    auto silentAsset = std::make_shared<AudioAsset>(GUID::Generate(), std::filesystem::path("audio-output-silence.wav"));
    ASSERT_TRUE(silentAsset->LoadFromData(
        AudioTestSupport::MakeTestToneWav(AudioTestSupport::kTestToneFrames, /*channelCount=*/1, std::int16_t{0})));
    Audio::PlayOptions options{};
    options.loop = true;
    options.bus = kSfxBus;
    const Audio::AudioEmitterHandle silentVoice = m_Audio->Play2D(m_Audio->ResolveClip(*silentAsset), options);
    ASSERT_TRUE(m_Audio->IsPlaying(silentVoice));
    EXPECT_EQ(m_Audio->GetBusMeterLevel(kSfxBus), 0.0f) << "the start of a silent voice raised the bus meter";

    const std::uint64_t silentUntil = m_CapturedFrames.load(std::memory_order_relaxed) + kSilentFrames;
    ASSERT_TRUE(UpdateUntil([this, silentUntil] { return m_CapturedFrames.load(std::memory_order_relaxed) > silentUntil; }));
    EXPECT_EQ(m_Audio->GetBusMeterLevel(kSfxBus), 0.0f) << "the bus meter rose with only silence on its bus";
    EXPECT_EQ(m_Audio->GetBusMeterLevel(kMasterBus), 0.0f) << "the master meter rose with only silence in the mix";

    const Audio::AudioEmitterHandle toneVoice = m_Audio->Play2D(m_ClipHandle, options);
    ASSERT_TRUE(toneVoice.IsValid());
    EXPECT_TRUE(UpdateUntil([this] { return m_Audio->GetBusMeterLevel(kSfxBus) > 0.0f; }))
        << "the bus meter never saw the tone on its bus";
}

// A frame of a second or more lets a meter fall all the way, but a sound that still plays at the
// same peak must keep the meter at that peak: an equal peak holds the meter as a higher one does.
TEST_F(SilentAudioOutputTest, ASteadySoundKeepsItsMetersUpAcrossLongFrames)
{
    constexpr Audio::AudioBusId kMasterBus = 0;
    constexpr Audio::AudioBusId kSfxBus = 2;
    constexpr float kLongFrameSeconds = 1.0f;
    constexpr int kLongFrames = 6;
    constexpr std::uint64_t kBlockFrames = 512;
    auto steadyAsset = std::make_shared<AudioAsset>(GUID::Generate(), std::filesystem::path("audio-output-steady.wav"));
    ASSERT_TRUE(steadyAsset->LoadFromData(
        AudioTestSupport::MakeTestToneWav(AudioTestSupport::kTestToneFrames, /*channelCount=*/1, std::int16_t{8192})));
    Audio::PlayOptions options{};
    options.loop = true;
    options.bus = kSfxBus;
    const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_Audio->ResolveClip(*steadyAsset), options);
    ASSERT_TRUE(m_Audio->IsPlaying(voice));
    ASSERT_TRUE(UpdateUntil([this] { return m_Audio->GetBusMeterLevel(kSfxBus) > 0.0f; }));

    for (int frame = 0; frame < kLongFrames; ++frame)
    {
        SCOPED_TRACE("long frame " + std::to_string(frame));
        ASSERT_TRUE(WaitForCapturedFrames(kBlockFrames));
        m_Audio->Update(kLongFrameSeconds);
        EXPECT_GT(m_Audio->GetBusMeterLevel(kSfxBus), 0.0f) << "the bus meter fell to 0 while its sound played";
        EXPECT_GT(m_Audio->GetBusMeterLevel(kMasterBus), 0.0f) << "the master meter fell to 0 while a sound played";
    }
    m_Audio->Stop(voice);
}

TEST(AudioSystemConfigDefaults, TheDefaultOutputIsSilent)
{
    EXPECT_EQ(Audio::AudioSystemConfig{}.output, Audio::AudioOutput::Silent);
}

TEST(AudioOutputEnvironment, SilentForcesNullBackendOverDeviceConfig)
{
    for (const std::string_view value : {"silent", " Silent\r"})
    {
        const EnvironmentInitResult result = InitializeWithEnvironment(Audio::AudioOutput::Device, value);
        ASSERT_TRUE(result.Initialized) << value;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "Audio: output Silent"), 1u) << value;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "Miniaudio backend initialized (backend=Null"),
                  1u)
            << value;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "is not an audio output"), 0u) << value;
    }
}

TEST(AudioOutputEnvironment, DeviceAndUnsetKeepConfiguredSilentOutput)
{
    for (const std::string_view value : {"", "device", " Device\n", "silent"})
    {
        const EnvironmentInitResult result = InitializeWithEnvironment(Audio::AudioOutput::Silent, value);
        ASSERT_TRUE(result.Initialized) << value;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "Audio: output Silent"), 1u) << value;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "Miniaudio backend initialized (backend=Null"),
                  1u)
            << value;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "is not an audio output"), 0u) << value;
    }
}

TEST(AudioOutputEnvironment, DeviceEnvironmentKeepsDeviceConfig)
{
    if (RunAsksForSilentAudio())
        GTEST_SKIP() << "the run asks for no audio device";

    const EnvironmentInitResult result = InitializeWithEnvironment(Audio::AudioOutput::Device, "device");
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "Audio: output Silent"), 0u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "is not an audio output"), 0u);
    if (result.Initialized)
    {
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(result.Lines, "Miniaudio backend initialized (backend=Null"),
                  0u);
    }
}

TEST(AudioOutputEnvironment, UnrecognizedValueWarnsOnceAndKeepsSilentConfig)
{
    for (const std::string_view invalidValue : {"mute", "   "})
    {
        const EnvironmentInitResult silentResult = InitializeWithEnvironment(Audio::AudioOutput::Silent, invalidValue);
        ASSERT_TRUE(silentResult.Initialized) << invalidValue;
        const std::string expectedNotice = "GE_AUDIO_OUTPUT='" + std::string(invalidValue) + "'";
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(silentResult.Lines, expectedNotice), 1u) << invalidValue;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(silentResult.Lines, "Recognized values: silent, device"),
                  1u)
            << invalidValue;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(silentResult.Lines,
                                                            "Miniaudio backend initialized (backend=Null"),
                  1u)
            << invalidValue;
    }
}

TEST(AudioOutputEnvironment, UnrecognizedValueWarnsOnceAndKeepsDeviceConfig)
{
    if (RunAsksForSilentAudio())
        GTEST_SKIP() << "the run asks for no audio device";

    const EnvironmentInitResult deviceResult = InitializeWithEnvironment(Audio::AudioOutput::Device, "mute");
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(deviceResult.Lines, "GE_AUDIO_OUTPUT='mute'"), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(deviceResult.Lines, "Audio: output Silent"), 0u);
    if (deviceResult.Initialized)
    {
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(deviceResult.Lines,
                                                            "Miniaudio backend initialized (backend=Null"),
                  0u);
    }
}
