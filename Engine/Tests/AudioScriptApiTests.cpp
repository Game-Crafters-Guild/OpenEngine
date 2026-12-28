// The Audio script API through both the direct C++ facade (GameEngine::Audio::Script) and the
// generated function table (GE_Audio_Table_v1) on the Silent output: interface hash checks, null
// argument refusals, headless NotInitialized contract, pre-initialize master mute, 2D and 3D
// playback, voice handle generation checks, live controls, falloff, bus routing, invalid bus
// guards, and main-thread enforcement.
#include "Audio/AudioScriptApi.h"
#include "Audio/AudioSystem.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "AudioOutputProbe.h"
#include "AudioTestTone.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Scripting/ScriptingABI.h"
#include "Scripting/ScriptsConfig.h"
#include "TestTempDir.h"
#include "scripting/Audio.script.gen.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using namespace GameEngine;
namespace ScriptApi = GameEngine::Audio::Script;

constexpr std::uint32_t kSettleBlocks = 4u;
constexpr std::uint32_t kMeasureBlocks = 8u;
constexpr std::chrono::seconds kBlockTimeout{3};
constexpr float kMeterReleaseDt = 1.0f;

const GE_Audio_Table_v1& Table()
{
    const void* table = nullptr;
    std::uint32_t size = 0u;
    EXPECT_EQ(GE_Audio_GetInterface(GE_Audio_Hash, &table, &size), GE_Result_Ok);
    EXPECT_EQ(size, sizeof(GE_Audio_Table_v1));
    return *static_cast<const GE_Audio_Table_v1*>(table);
}

std::string LastScriptError()
{
    char buffer[512] = {};
    std::int32_t length = 0;
    EXPECT_EQ(GE_GetLastScriptError(buffer, static_cast<std::int32_t>(sizeof(buffer)), &length), GE_Result_Ok);
    return std::string(buffer, static_cast<std::size_t>(std::min<std::int32_t>(length, sizeof(buffer))));
}

bool MeasurePeaks(Audio::AudioSystem& audio, float& outCapturePeak, float& outMasterMeterPeak)
{
    auto probe = std::make_shared<AudioTestSupport::OutputProbe>();
    audio.SetOutputCaptureCallback(
        [probe](const float* samples, std::uint32_t frames, std::uint32_t channels, std::uint32_t)
        { probe->OnBlock(samples, frames, channels); });

    bool ok = probe->WaitForBlocks(kSettleBlocks, kBlockTimeout);
    float loudestMasterMeter = 0.0f;
    if (ok)
    {
        probe->ResetPeaks();
        for (std::uint32_t blockIndex = 0u; blockIndex < kMeasureBlocks; ++blockIndex)
        {
            if (!probe->WaitForBlocks(1u, kBlockTimeout))
            {
                ok = false;
                break;
            }
            audio.Update(kMeterReleaseDt);
            loudestMasterMeter = std::max(loudestMasterMeter, audio.GetBusMeterLevel(0u));
        }
    }

    audio.SetOutputCaptureCallback(nullptr);
    outCapturePeak = probe->MaxPeak.load(std::memory_order_relaxed);
    outMasterMeterPeak = loudestMasterMeter;
    return ok;
}

GUID RegisterTone(Audio::AudioSystem& audio)
{
    const GUID clipGuid = GUID::Generate();
    auto asset = std::make_shared<AudioAsset>(clipGuid, std::filesystem::path("audio-script-api-tone.wav"));
    EXPECT_TRUE(asset->LoadFromData(AudioTestSupport::MakeTestToneWav()));
    EXPECT_TRUE(audio.ResolveClip(*asset).IsValid());
    return clipGuid;
}

class AudioScriptApiEngineTest : public ::testing::Test
{
  protected:
    void StartEngine(bool headless)
    {
        m_OriginalWorkingDirectory = std::filesystem::current_path();
        m_Workspace = TestUtils::MakeUniqueTempDirectory("AudioScriptApiTests");

        ApplicationConfig config{};
        config.Name = "AudioScriptApiTests";
        config.Headless = headless;
        config.AudioOutput = Audio::AudioOutput::Silent;
        config.WorkspaceDirectory = m_Workspace.string();
        config.AssetDirectory = "Assets";

        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;

        EngineCore& engine = EngineCore::GetInstance();
        engine.SetScriptsConfig(scripts);
        ASSERT_TRUE(engine.Initialize(config));
        m_EngineInitialized = true;
    }

    void TearDown() override
    {
        if (m_EngineInitialized)
        {
            EngineCore::GetInstance().Shutdown();
            m_EngineInitialized = false;
        }
        std::error_code errorCode;
        if (!m_OriginalWorkingDirectory.empty())
            std::filesystem::current_path(m_OriginalWorkingDirectory, errorCode);
        if (!m_Workspace.empty())
            std::filesystem::remove_all(m_Workspace, errorCode);
    }

    std::filesystem::path m_OriginalWorkingDirectory;
    std::filesystem::path m_Workspace;
    bool m_EngineInitialized = false;
};

// A script play call with no clip (a null GUID) returns an invalid handle and logs one warning
// that states the fix.
TEST(AudioScriptApiDirectTest, APlayCallWithNoClipLogsOneWarningThatStatesTheFix)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    AssetManager assets;
    Audio::AudioSystem audio(assets);

    EXPECT_EQ(ScriptApi::Play2D(audio, GUID{}).Version, 0u);
    EXPECT_EQ(ScriptApi::Play3D(audio, GUID{}, Mathematics::WorldPosition{}, Mathematics::Vector3{}).Version, 0u);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(
                  lines, "Audio: Play2D failed - no clip is set (the clip GUID is null). Pass the GUID of an audio clip."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(
                  lines, "Audio: Play3D failed - no clip is set (the clip GUID is null). Pass the GUID of an audio clip."),
              1u);
}

TEST(AudioScriptApiDirectTest, UninitializedSystemReturnsSafeDefaultsAndPreservesPreInitMute)
{
    AssetManager assets;
    Audio::AudioSystem audio(assets);

    const GUID clipGuid = GUID::Generate();
    const ScriptApi::AudioVoiceHandle voice2D = ScriptApi::Play2D(audio, clipGuid);
    EXPECT_EQ(voice2D.Index, 0u);
    EXPECT_EQ(voice2D.Version, 0u);

    const ScriptApi::AudioVoiceHandle voice3D =
        ScriptApi::Play3D(audio, clipGuid, Mathematics::WorldPosition{1.0, 2.0, 3.0}, Mathematics::Vector3{});
    EXPECT_EQ(voice3D.Index, 0u);
    EXPECT_EQ(voice3D.Version, 0u);

    EXPECT_FALSE(ScriptApi::IsAlive(audio, voice2D));
    EXPECT_FALSE(ScriptApi::IsPlaying(audio, voice2D));
    EXPECT_FALSE(ScriptApi::IsPaused(audio, voice2D));
    EXPECT_FLOAT_EQ(ScriptApi::GetVolume(audio, voice2D), 0.0f);
    EXPECT_FLOAT_EQ(ScriptApi::GetPitch(audio, voice2D), 0.0f);
    EXPECT_FLOAT_EQ(ScriptApi::GetPan(audio, voice2D), 0.0f);
    EXPECT_EQ(ScriptApi::GetAliveVoiceCount(audio), 0u);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, ScriptApi::AudioBus::Master), 1.0f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, static_cast<ScriptApi::AudioBus>(6u)), 0.0f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusMeterLevel(audio, ScriptApi::AudioBus::Master), 0.0f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusMeterLevel(audio, static_cast<ScriptApi::AudioBus>(99u)), 0.0f);

    const ScriptApi::AudioFalloff defaultFalloff = ScriptApi::GetFalloff(audio, voice2D);
    EXPECT_EQ(defaultFalloff.Model, ScriptApi::AudioAttenuationModel::Inverse);
    EXPECT_FLOAT_EQ(defaultFalloff.MinDistance, 1.0f);
    EXPECT_FLOAT_EQ(defaultFalloff.MaxDistance, 10000.0f);
    EXPECT_FLOAT_EQ(defaultFalloff.Rolloff, 1.0f);

    // Script master mute set before Initialize stays active without touching host master mute.
    EXPECT_FALSE(ScriptApi::IsMasterMuted(audio));
    EXPECT_FALSE(audio.IsMasterMuted());
    ScriptApi::SetMasterMuted(audio, true);
    EXPECT_TRUE(ScriptApi::IsMasterMuted(audio));
    EXPECT_TRUE(audio.IsScriptMuted());
    EXPECT_FALSE(audio.IsMasterMuted());

    Audio::AudioSystemConfig config{};
    config.maxVoices = 8u;
    config.output = Audio::AudioOutput::Silent;
    ASSERT_TRUE(audio.Initialize(config));
    EXPECT_TRUE(ScriptApi::IsMasterMuted(audio));
    EXPECT_FALSE(audio.IsMasterMuted());

    const GUID toneGuid = RegisterTone(audio);
    ScriptApi::AudioPlayOptions options{};
    options.Loop = true;
    options.Volume = 0.5f;
    const ScriptApi::AudioVoiceHandle playing = ScriptApi::Play2D(audio, toneGuid, options);
    ASSERT_NE(playing.Version, 0u);
    ASSERT_TRUE(ScriptApi::IsPlaying(audio, playing));

    float capturePeak = 0.0f;
    float masterMeterPeak = 0.0f;
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_GT(capturePeak, 0.0f);
    EXPECT_FLOAT_EQ(masterMeterPeak, 0.0f);

    ScriptApi::SetMasterMuted(audio, false);
    EXPECT_FALSE(ScriptApi::IsMasterMuted(audio));
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_GT(masterMeterPeak, 0.0f);

    audio.Shutdown();
}

TEST(AudioScriptApiDirectTest, ScriptMuteIsIndependentOfHostMasterMute)
{
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    Audio::AudioSystemConfig config{};
    config.maxVoices = 8u;
    config.output = Audio::AudioOutput::Silent;
    ASSERT_TRUE(audio.Initialize(config));

    const GUID toneGuid = RegisterTone(audio);
    ScriptApi::AudioPlayOptions options{};
    options.Loop = true;
    options.Volume = 0.5f;
    const ScriptApi::AudioVoiceHandle playing = ScriptApi::Play2D(audio, toneGuid, options);
    ASSERT_TRUE(ScriptApi::IsPlaying(audio, playing));

    float capturePeak = 0.0f;
    float masterMeterPeak = 0.0f;

    // Script mute silences speakers without writing the host master mute flag (editor Audio Enabled).
    ScriptApi::SetMasterMuted(audio, true);
    EXPECT_TRUE(ScriptApi::IsMasterMuted(audio));
    EXPECT_FALSE(audio.IsMasterMuted());
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_GT(capturePeak, 0.0f);
    EXPECT_FLOAT_EQ(masterMeterPeak, 0.0f);

    // Host master mute cannot be cleared or overridden by scripts.
    ScriptApi::SetMasterMuted(audio, false);
    audio.SetMasterMuted(true);
    EXPECT_TRUE(audio.IsMasterMuted());
    EXPECT_FALSE(ScriptApi::IsMasterMuted(audio));
    ScriptApi::SetMasterMuted(audio, false);
    EXPECT_TRUE(audio.IsMasterMuted());
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_GT(capturePeak, 0.0f);
    EXPECT_FLOAT_EQ(masterMeterPeak, 0.0f);

    // Both active: clearing host mute leaves speakers muted until script mute is also cleared.
    ScriptApi::SetMasterMuted(audio, true);
    audio.SetMasterMuted(false);
    EXPECT_FALSE(audio.IsMasterMuted());
    EXPECT_TRUE(audio.IsScriptMuted());
    EXPECT_TRUE(ScriptApi::IsMasterMuted(audio));
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_GT(capturePeak, 0.0f);
    EXPECT_FLOAT_EQ(masterMeterPeak, 0.0f);

    // Clearing script mute (as editor Play exit does) restores output when host mute is off.
    audio.SetScriptMuted(false);
    EXPECT_FALSE(ScriptApi::IsMasterMuted(audio));
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_GT(masterMeterPeak, 0.0f);

    // Clearing script mute preserves an active host mute.
    audio.SetMasterMuted(true);
    ScriptApi::SetMasterMuted(audio, true);
    audio.SetScriptMuted(false);
    EXPECT_FALSE(ScriptApi::IsMasterMuted(audio));
    EXPECT_TRUE(audio.IsMasterMuted());
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_FLOAT_EQ(masterMeterPeak, 0.0f);

    // Script mute survives Shutdown/Initialize independently of host mute.
    audio.SetMasterMuted(false);
    ScriptApi::SetMasterMuted(audio, true);
    audio.Shutdown();
    ASSERT_TRUE(audio.Initialize(config));
    EXPECT_TRUE(ScriptApi::IsMasterMuted(audio));
    EXPECT_FALSE(audio.IsMasterMuted());

    audio.Shutdown();
}

TEST(AudioScriptApiDirectTest, HandleIndexAndVersionRoundTripDistinctlyWithoutSwapping)
{
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    Audio::AudioSystemConfig config{};
    config.maxVoices = 8u;
    config.output = Audio::AudioOutput::Silent;
    ASSERT_TRUE(audio.Initialize(config));

    const GUID toneGuid = RegisterTone(audio);
    ScriptApi::AudioPlayOptions options{};
    options.Loop = true;

    const ScriptApi::AudioVoiceHandle firstVoice = ScriptApi::Play2D(audio, toneGuid, options);
    const ScriptApi::AudioVoiceHandle secondVoice = ScriptApi::Play2D(audio, toneGuid, options);
    ASSERT_EQ(firstVoice.Index, 0u);
    ASSERT_EQ(firstVoice.Version, 1u);
    ASSERT_EQ(secondVoice.Index, 1u);
    ASSERT_EQ(secondVoice.Version, 1u);
    EXPECT_EQ(ScriptApi::GetAliveVoiceCount(audio), 2u);

    ScriptApi::Stop(audio, firstVoice);
    EXPECT_FALSE(ScriptApi::IsAlive(audio, firstVoice));
    EXPECT_TRUE(ScriptApi::IsAlive(audio, secondVoice));

    // Reusing slot 0 increments Version to 2 so Index (0) != Version (2).
    const ScriptApi::AudioVoiceHandle reusedVoice = ScriptApi::Play2D(audio, toneGuid, options);
    EXPECT_EQ(reusedVoice.Index, 0u);
    EXPECT_EQ(reusedVoice.Version, 2u);
    EXPECT_TRUE(ScriptApi::IsAlive(audio, reusedVoice));

    const ScriptApi::AudioVoiceHandle swappedHandle{reusedVoice.Version, reusedVoice.Index};
    EXPECT_FALSE(ScriptApi::IsAlive(audio, swappedHandle));
    EXPECT_FALSE(ScriptApi::IsAlive(audio, firstVoice));

    // Stopping the swapped handle must not disturb the live voice in slot 0.
    ScriptApi::Stop(audio, swappedHandle);
    EXPECT_TRUE(ScriptApi::IsAlive(audio, reusedVoice));

    ScriptApi::Stop(audio, secondVoice);
    ScriptApi::Stop(audio, reusedVoice);
    EXPECT_EQ(ScriptApi::GetAliveVoiceCount(audio), 0u);
    audio.Shutdown();
}

// The script read-back gives the native read-back per channel, and the full channel count also to a
// short span. A 2D voice at volume 0.5 and pan -0.5 has 0.5 on the left and 0.25 on the right.
TEST(AudioScriptApiDirectTest, GetVoiceChannelGainsWritesEachChannelAndCountsThemAll)
{
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    Audio::AudioSystemConfig config{};
    config.output = Audio::AudioOutput::Silent;
    ASSERT_TRUE(audio.Initialize(config));
    auto probe = std::make_shared<AudioTestSupport::OutputProbe>();
    audio.SetOutputCaptureCallback([probe](const float* samples, std::uint32_t frames, std::uint32_t channels,
                                           std::uint32_t) { probe->OnBlock(samples, frames, channels); });

    ScriptApi::AudioPlayOptions options{};
    options.Loop = true;
    options.Volume = 0.5f;
    options.Pan = -0.5f;
    const ScriptApi::AudioVoiceHandle voice = ScriptApi::Play2D(audio, RegisterTone(audio), options);
    ASSERT_TRUE(ScriptApi::IsPlaying(audio, voice));
    ASSERT_TRUE(probe->WaitForBlocks(kSettleBlocks, kBlockTimeout));

    std::array<ScriptApi::AudioChannelGain, 2> gains{};
    EXPECT_EQ(ScriptApi::GetVoiceChannelGains(audio, voice, gains), 2);
    EXPECT_FLOAT_EQ(gains[0].Gain, 0.5f);
    EXPECT_FLOAT_EQ(gains[1].Gain, 0.25f);
    EXPECT_EQ(ScriptApi::GetVoiceChannelGains(audio, voice, {}), 2) << "a span of 0 asks for the count";

    ScriptApi::Stop(audio, voice);
    EXPECT_EQ(ScriptApi::GetVoiceChannelGains(audio, voice, gains), 0);
    audio.SetOutputCaptureCallback(nullptr);
    audio.Shutdown();
}

TEST(AudioScriptApiDirectTest, BusRoutingAndOutOfRangeBusValidation)
{
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    Audio::AudioSystemConfig config{};
    config.maxVoices = 8u;
    config.output = Audio::AudioOutput::Silent;
    ASSERT_TRUE(audio.Initialize(config));

    const GUID toneGuid = RegisterTone(audio);
    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::Master, 0.85f);
    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::Music, 0.6f);
    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::SFX, 0.5f);
    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::UI, 0.4f);
    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::VO, 0.3f);
    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::Aux, 0.2f);

    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, ScriptApi::AudioBus::Master), 0.85f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, ScriptApi::AudioBus::Music), 0.6f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, ScriptApi::AudioBus::SFX), 0.5f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, ScriptApi::AudioBus::UI), 0.4f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, ScriptApi::AudioBus::VO), 0.3f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, ScriptApi::AudioBus::Aux), 0.2f);

    // Non-finite and out-of-range bus writes leave Master and valid buses untouched.
    const auto invalidBus = static_cast<ScriptApi::AudioBus>(42u);
    ScriptApi::SetBusVolume(audio, invalidBus, 0.0f);
    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::Master, std::numeric_limits<float>::quiet_NaN());
    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::Master, std::numeric_limits<float>::infinity());
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, ScriptApi::AudioBus::Master), 0.85f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusVolume(audio, invalidBus), 0.0f);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusMeterLevel(audio, invalidBus), 0.0f);

    // A bus volume change does not move the meter; the mixed signal of a voice on Music does.
    audio.Update(kMeterReleaseDt);
    EXPECT_FLOAT_EQ(ScriptApi::GetBusMeterLevel(audio, ScriptApi::AudioBus::Music), 0.0f);

    ScriptApi::AudioPlayOptions musicOptions{};
    musicOptions.Loop = true;
    musicOptions.Volume = 0.5f;
    musicOptions.Bus = ScriptApi::AudioBus::Music;
    const ScriptApi::AudioVoiceHandle musicVoice = ScriptApi::Play2D(audio, toneGuid, musicOptions);
    ASSERT_TRUE(ScriptApi::IsPlaying(audio, musicVoice));

    float capturePeak = 0.0f;
    float masterMeterPeak = 0.0f;
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_GT(capturePeak, 0.0f);
    EXPECT_GT(ScriptApi::GetBusMeterLevel(audio, ScriptApi::AudioBus::Music), 0.0f);

    ScriptApi::SetBusVolume(audio, ScriptApi::AudioBus::Music, 0.0f);
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_FLOAT_EQ(capturePeak, 0.0f);

    // Unrecognized bus on PlayOptions routes safely to Master.
    ScriptApi::Stop(audio, musicVoice);
    ScriptApi::AudioPlayOptions fallbackOptions{};
    fallbackOptions.Loop = true;
    fallbackOptions.Volume = 0.5f;
    fallbackOptions.Bus = invalidBus;
    const ScriptApi::AudioVoiceHandle masterFallback = ScriptApi::Play2D(audio, toneGuid, fallbackOptions);
    ASSERT_TRUE(ScriptApi::IsPlaying(audio, masterFallback));
    ASSERT_TRUE(MeasurePeaks(audio, capturePeak, masterMeterPeak));
    EXPECT_GT(capturePeak, 0.0f);

    audio.Shutdown();
}

TEST_F(AudioScriptApiEngineTest, HashMismatchAndNullArgumentsAreRefused)
{
    const void* table = nullptr;
    std::uint32_t size = 0u;
    EXPECT_EQ(GE_Audio_GetInterface(GE_Audio_Hash ^ 1ull, &table, &size), GE_Result_InvalidArg);
    EXPECT_EQ(table, nullptr);
    EXPECT_EQ(size, 0u);
    EXPECT_FALSE(LastScriptError().empty());

    const GE_Audio_Table_v1& audioTable = Table();
    ScriptApi::AudioVoiceHandle voice{};
    ScriptApi::AudioPlayOptions options{};
    EXPECT_EQ(audioTable.Play2D(nullptr, &options, &voice), GE_Result_InvalidArg);
    EXPECT_EQ(audioTable.GetAliveVoiceCount(nullptr), GE_Result_InvalidArg);
    EXPECT_EQ(audioTable.IsMasterMuted(nullptr), GE_Result_InvalidArg);
}

TEST_F(AudioScriptApiEngineTest, HeadlessEngineReturnsNotInitializedAcrossTable)
{
    StartEngine(/*headless=*/true);
    ASSERT_EQ(EngineCore::GetInstance().GetAudioSystem(), nullptr);

    const GE_Audio_Table_v1& audioTable = Table();
    const GUID clipGuid = GUID::Generate();
    const ScriptApi::AudioPlayOptions options{};
    ScriptApi::AudioVoiceHandle voice{7u, 9u};
    EXPECT_EQ(audioTable.Play2D(&clipGuid, &options, &voice), GE_Result_NotInitialized);
    EXPECT_EQ(voice.Index, 0u);
    EXPECT_EQ(voice.Version, 0u);

    std::uint32_t aliveCount = 99u;
    EXPECT_EQ(audioTable.GetAliveVoiceCount(&aliveCount), GE_Result_NotInitialized);
    EXPECT_EQ(aliveCount, 0u);

    float busVolume = 99.0f;
    EXPECT_EQ(audioTable.GetBusVolume(ScriptApi::AudioBus::SFX, &busVolume), GE_Result_NotInitialized);
    EXPECT_FLOAT_EQ(busVolume, 0.0f);

    std::uint8_t muted = 1u;
    EXPECT_EQ(audioTable.IsMasterMuted(&muted), GE_Result_NotInitialized);
    EXPECT_EQ(muted, 0u);

    EXPECT_EQ(audioTable.SetMasterMuted(1u), GE_Result_NotInitialized);
}

TEST_F(AudioScriptApiEngineTest, GeneratedTableCoversEveryFunctionAndRefusesWorkerThreads)
{
    StartEngine(/*headless=*/false);
    Audio::AudioSystem* audio = EngineCore::GetInstance().GetAudioSystem();
    ASSERT_NE(audio, nullptr);
    ASSERT_TRUE(audio->IsInitialized());

    const GE_Audio_Table_v1& audioTable = Table();
    const GUID toneGuid = RegisterTone(*audio);

    // Null GUID returns invalid voice handle without allocating a voice.
    const GUID emptyGuid{};
    const ScriptApi::AudioPlayOptions defaultOptions{};
    ScriptApi::AudioVoiceHandle emptyVoice{5u, 5u};
    EXPECT_EQ(audioTable.Play2D(&emptyGuid, &defaultOptions, &emptyVoice), GE_Result_Ok);
    EXPECT_EQ(emptyVoice.Index, 0u);
    EXPECT_EQ(emptyVoice.Version, 0u);

    // 2D voice through the generated table.
    ScriptApi::AudioPlayOptions options2D{};
    options2D.Volume = 0.7f;
    options2D.Pitch = 1.1f;
    options2D.Pan = -0.25f;
    options2D.Loop = true;
    options2D.Bus = ScriptApi::AudioBus::UI;
    ScriptApi::AudioVoiceHandle voice2D{};
    ASSERT_EQ(audioTable.Play2D(&toneGuid, &options2D, &voice2D), GE_Result_Ok);
    EXPECT_NE(voice2D.Version, 0u);

    std::uint8_t alive = 0u;
    std::uint8_t playing = 0u;
    std::uint8_t paused = 0u;
    EXPECT_EQ(audioTable.IsAlive(&voice2D, &alive), GE_Result_Ok);
    EXPECT_EQ(audioTable.IsPlaying(&voice2D, &playing), GE_Result_Ok);
    EXPECT_EQ(audioTable.IsPaused(&voice2D, &paused), GE_Result_Ok);
    EXPECT_EQ(alive, 1u);
    EXPECT_EQ(playing, 1u);
    EXPECT_EQ(paused, 0u);

    EXPECT_EQ(audioTable.SetVolume(&voice2D, 0.4f), GE_Result_Ok);
    EXPECT_EQ(audioTable.SetPitch(&voice2D, 1.5f), GE_Result_Ok);
    EXPECT_EQ(audioTable.SetPan(&voice2D, 0.6f), GE_Result_Ok);

    float volume = 0.0f;
    float pitch = 0.0f;
    float pan = 0.0f;
    EXPECT_EQ(audioTable.GetVolume(&voice2D, &volume), GE_Result_Ok);
    EXPECT_EQ(audioTable.GetPitch(&voice2D, &pitch), GE_Result_Ok);
    EXPECT_EQ(audioTable.GetPan(&voice2D, &pan), GE_Result_Ok);
    EXPECT_FLOAT_EQ(volume, 0.4f);
    EXPECT_FLOAT_EQ(pitch, 1.5f);
    EXPECT_FLOAT_EQ(pan, 0.6f);

    EXPECT_EQ(audioTable.Pause(&voice2D), GE_Result_Ok);
    EXPECT_EQ(audioTable.IsPaused(&voice2D, &paused), GE_Result_Ok);
    EXPECT_EQ(audioTable.IsPlaying(&voice2D, &playing), GE_Result_Ok);
    EXPECT_EQ(paused, 1u);
    EXPECT_EQ(playing, 0u);

    // A paused voice is heard at 0 on each output channel of the stereo Silent output.
    std::array<ScriptApi::AudioChannelGain, 2> pausedGains{ScriptApi::AudioChannelGain{-1.0f},
                                                           ScriptApi::AudioChannelGain{-1.0f}};
    std::int32_t channelCount = 0;
    EXPECT_EQ(audioTable.GetVoiceChannelGains(&voice2D, pausedGains.data(), 2, &channelCount), GE_Result_Ok);
    EXPECT_EQ(channelCount, 2);
    EXPECT_EQ(pausedGains[0].Gain, 0.0f);
    EXPECT_EQ(pausedGains[1].Gain, 0.0f);

    EXPECT_EQ(audioTable.Resume(&voice2D), GE_Result_Ok);
    EXPECT_EQ(audioTable.IsPaused(&voice2D, &paused), GE_Result_Ok);
    EXPECT_EQ(audioTable.IsPlaying(&voice2D, &playing), GE_Result_Ok);
    EXPECT_EQ(paused, 0u);
    EXPECT_EQ(playing, 1u);

    // 3D voice and falloff conversion (including out-of-range attenuation model fallback to Inverse).
    const Mathematics::WorldPosition position{12.5, 0.0, 4.0};
    const Mathematics::Vector3 velocity{0.0f, 0.0f, 2.0f};
    ScriptApi::AudioPlayOptions options3D{};
    options3D.Loop = true;
    options3D.Bus = ScriptApi::AudioBus::SFX;
    options3D.Falloff = ScriptApi::AudioFalloff{ScriptApi::AudioAttenuationModel::Linear, 2.0f, 50.0f, 1.5f};
    ScriptApi::AudioVoiceHandle voice3D{};
    ASSERT_EQ(audioTable.Play3D(&toneGuid, &position, &velocity, &options3D, &voice3D), GE_Result_Ok);
    EXPECT_NE(voice3D.Version, 0u);

    const Mathematics::WorldPosition movedPosition{20.0, 1.0, 0.0};
    EXPECT_EQ(audioTable.SetEmitter3D(&voice3D, &movedPosition, &velocity), GE_Result_Ok);

    ScriptApi::AudioFalloff readFalloff{};
    EXPECT_EQ(audioTable.GetFalloff(&voice3D, &readFalloff), GE_Result_Ok);
    EXPECT_EQ(readFalloff.Model, ScriptApi::AudioAttenuationModel::Linear);
    EXPECT_FLOAT_EQ(readFalloff.MinDistance, 2.0f);
    EXPECT_FLOAT_EQ(readFalloff.MaxDistance, 50.0f);
    EXPECT_FLOAT_EQ(readFalloff.Rolloff, 1.5f);

    const ScriptApi::AudioFalloff exponentialFalloff{ScriptApi::AudioAttenuationModel::Exponential, 3.0f, 60.0f, 2.0f};
    EXPECT_EQ(audioTable.SetFalloff(&voice3D, &exponentialFalloff), GE_Result_Ok);
    EXPECT_EQ(audioTable.GetFalloff(&voice3D, &readFalloff), GE_Result_Ok);
    EXPECT_EQ(readFalloff.Model, ScriptApi::AudioAttenuationModel::Exponential);

    const ScriptApi::AudioFalloff noneFalloff{ScriptApi::AudioAttenuationModel::None, 3.0f, 60.0f, 1.0f};
    EXPECT_EQ(audioTable.SetFalloff(&voice3D, &noneFalloff), GE_Result_Ok);
    EXPECT_EQ(audioTable.GetFalloff(&voice3D, &readFalloff), GE_Result_Ok);
    EXPECT_EQ(readFalloff.Model, ScriptApi::AudioAttenuationModel::None);

    const ScriptApi::AudioFalloff unknownModelFalloff{
        static_cast<ScriptApi::AudioAttenuationModel>(77u), 3.0f, 60.0f, 1.0f};
    EXPECT_EQ(audioTable.SetFalloff(&voice3D, &unknownModelFalloff), GE_Result_Ok);
    EXPECT_EQ(audioTable.GetFalloff(&voice3D, &readFalloff), GE_Result_Ok);
    EXPECT_EQ(readFalloff.Model, ScriptApi::AudioAttenuationModel::Inverse);

    std::uint32_t aliveCount = 0u;
    EXPECT_EQ(audioTable.GetAliveVoiceCount(&aliveCount), GE_Result_Ok);
    EXPECT_EQ(aliveCount, 2u);

    // Bus volume, bus meter, and master mute through the table.
    EXPECT_EQ(audioTable.SetBusVolume(ScriptApi::AudioBus::Aux, 0.35f), GE_Result_Ok);
    float auxVolume = 0.0f;
    float auxMeter = 0.0f;
    EXPECT_EQ(audioTable.GetBusVolume(ScriptApi::AudioBus::Aux, &auxVolume), GE_Result_Ok);
    EXPECT_EQ(audioTable.GetBusMeterLevel(ScriptApi::AudioBus::Aux, &auxMeter), GE_Result_Ok);
    EXPECT_FLOAT_EQ(auxVolume, 0.35f);
    EXPECT_GE(auxMeter, 0.0f);

    std::uint8_t muted = 0u;
    EXPECT_EQ(audioTable.SetMasterMuted(1u), GE_Result_Ok);
    EXPECT_EQ(audioTable.IsMasterMuted(&muted), GE_Result_Ok);
    EXPECT_EQ(muted, 1u);
    EXPECT_FALSE(audio->IsMasterMuted());
    EXPECT_EQ(audioTable.SetMasterMuted(0u), GE_Result_Ok);
    EXPECT_EQ(audioTable.IsMasterMuted(&muted), GE_Result_Ok);
    EXPECT_EQ(muted, 0u);

    // Stop each voice via its handle.
    EXPECT_EQ(audioTable.Stop(&voice2D), GE_Result_Ok);
    EXPECT_EQ(audioTable.GetAliveVoiceCount(&aliveCount), GE_Result_Ok);
    EXPECT_EQ(aliveCount, 1u);
    EXPECT_EQ(audioTable.Stop(&voice3D), GE_Result_Ok);
    EXPECT_EQ(audioTable.GetAliveVoiceCount(&aliveCount), GE_Result_Ok);
    EXPECT_EQ(aliveCount, 0u);

    // Calls off the main thread are refused with a clear diagnostic.
    GE_Result workerResult = GE_Result_Ok;
    std::string workerError;
    std::thread worker(
        [&audioTable, &workerResult, &workerError]()
        {
            std::uint32_t workerCount = 0u;
            workerResult = audioTable.GetAliveVoiceCount(&workerCount);
            workerError = LastScriptError();
        });
    worker.join();
    EXPECT_EQ(workerResult, GE_Result_Fail);
    EXPECT_NE(workerError.find("off the main thread"), std::string::npos) << workerError;
}

} // namespace
