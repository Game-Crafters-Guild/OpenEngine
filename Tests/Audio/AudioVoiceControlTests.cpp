// AudioVoiceControlTests.cpp — live control of a voice after it starts:
// volume, pitch and pan setters, pause and resume, on playing voices, pending
// voices (clip still loading) and stale handles.
//
// Harness shape: a REAL AudioSystem on the Silent output (miniaudio's null
// backend: voices advance on the device clock and no device opens). Playing
// voices use an in-memory clip; pending voices use a clip whose load is held
// on the asset job system by a gate job, so the voice stays pending until the
// test releases it.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "Audio/AudioSystem.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"

#include "AudioHeldClipLoad.h"
#include "AudioSlotVersion.h"
#include "AudioTestTone.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using GameEngine::AssetManager;
using GameEngine::AudioAsset;
using GameEngine::GUID;
namespace Audio = GameEngine::Audio;

namespace
{

constexpr float kDt = 0.016f;

// The tone clip is 0.5 s; every wait below allows ten times that.
constexpr std::chrono::seconds kPlaybackTimeout{5};

// Steps the audio system until the predicate holds or the timeout passes.
// Real time has to pass: voices advance on the audio device's own thread.
bool UpdateUntil(Audio::AudioSystem& audio, const std::function<bool()>& done)
{
    const auto deadline = std::chrono::steady_clock::now() + kPlaybackTimeout;
    while (!done())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        audio.Update(kDt);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// A loaded asset that cannot fill a clip: a WAV with no frames, under the default load policy.
std::shared_ptr<AudioAsset> MakeUnfillableAsset(const GUID& guid)
{
    auto asset = std::make_shared<AudioAsset>(guid, std::filesystem::path("unfillable-tone.wav"));
    EXPECT_TRUE(asset->LoadFromData(AudioTestSupport::MakeTestToneWav(/*frameCount=*/0)));
    return asset;
}

Audio::PlayOptions LoopingOptions()
{
    Audio::PlayOptions opts{};
    opts.loop = true;
    return opts;
}

Audio::PlayOptions LoopingPlayOptions(float volume, float pitch, float pan)
{
    Audio::PlayOptions opts = LoopingOptions();
    opts.volume = volume;
    opts.pitch = pitch;
    opts.pan = pan;
    return opts;
}

} // namespace

class AudioVoiceControlTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Assets = std::make_unique<AssetManager>();
        m_Audio = std::make_unique<Audio::AudioSystem>(*m_Assets);

        Audio::AudioSystemConfig config{};
        config.maxVoices = 32;
        config.output = Audio::AudioOutput::Silent; // voices advance on the null backend; no device
        if (!m_Audio->Initialize(config))
            GTEST_SKIP() << "no audio backend available (miniaudio engine init failed)";

        m_ClipAsset = std::make_shared<AudioAsset>(GUID::Generate(),
                                                   std::filesystem::path("voice-control-test-tone.wav"));
        ASSERT_TRUE(m_ClipAsset->LoadFromData(AudioTestSupport::MakeTestToneWav()));
        m_Clip = m_Audio->ResolveClip(*m_ClipAsset);
        ASSERT_TRUE(m_Clip.IsValid());
    }

    Audio::AudioEmitterHandle PlayStarted(const Audio::PlayOptions& opts)
    {
        const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_Clip, opts);
        EXPECT_TRUE(m_Audio->IsPlaying(voice)) << "a ready clip starts inside Play2D";
        return voice;
    }

    // Plays a looping voice on the fixture's clip and one on a second clip, sends the asset
    // event for the fixture's clip, and checks that only the fixture clip's voice stops.
    void ExpectClipEventStopsOnlyItsOwnVoices(GameEngine::AssetEventType eventType)
    {
        auto otherAsset = std::make_shared<AudioAsset>(GUID::Generate(), std::filesystem::path("other-test-tone.wav"));
        ASSERT_TRUE(otherAsset->LoadFromData(AudioTestSupport::MakeTestToneWav()));
        const Audio::AudioEmitterHandle voice = PlayStarted(LoopingOptions());
        const Audio::AudioEmitterHandle otherVoice = m_Audio->Play2D(m_Audio->ResolveClip(*otherAsset), LoopingOptions());
        ASSERT_TRUE(m_Audio->IsPlaying(otherVoice));

        const GameEngine::AssetEvent event(eventType, m_ClipAsset->GetGUID(), GameEngine::AssetType::Audio, {});
        m_Assets->GetEventDispatcher().DispatchEvent(event);
        m_Audio->Update(0.0f);

        EXPECT_FALSE(m_Audio->IsAlive(voice)) << "the voice of the changed clip still plays";
        EXPECT_TRUE(m_Audio->IsPlaying(otherVoice)) << "the voice of another clip stopped";
    }

    std::unique_ptr<AssetManager> m_Assets;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    std::shared_ptr<AudioAsset> m_ClipAsset;
    Audio::AudioClipHandle m_Clip{};
};

TEST_F(AudioVoiceControlTest, SettersReachPlayingVoice)
{
    const Audio::AudioEmitterHandle voice = PlayStarted(LoopingOptions());

    m_Audio->SetVolume(voice, 0.25f);
    m_Audio->SetPitch(voice, 1.5f);
    m_Audio->SetPan(voice, -0.5f);

    EXPECT_FLOAT_EQ(m_Audio->GetVolume(voice), 0.25f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(voice), 1.5f);
    EXPECT_FLOAT_EQ(m_Audio->GetPan(voice), -0.5f);
    EXPECT_TRUE(m_Audio->IsPlaying(voice));
}

TEST_F(AudioVoiceControlTest, PanFromPlayOptionsAppliesAtStart)
{
    Audio::PlayOptions opts = LoopingOptions();
    opts.pan = 0.75f;
    const Audio::AudioEmitterHandle voice = PlayStarted(opts);

    EXPECT_FLOAT_EQ(m_Audio->GetPan(voice), 0.75f);
}

TEST_F(AudioVoiceControlTest, SettersClampOrIgnoreOutOfRangeValues)
{
    const Audio::AudioEmitterHandle voice = PlayStarted(LoopingOptions());
    m_Audio->SetPitch(voice, 1.25f);

    m_Audio->SetVolume(voice, -1.0f);
    m_Audio->SetPitch(voice, 0.0f);
    m_Audio->SetPitch(voice, -2.0f);
    m_Audio->SetPan(voice, 3.0f);

    EXPECT_FLOAT_EQ(m_Audio->GetVolume(voice), 0.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(voice), 1.25f) << "non-positive pitch is ignored";
    EXPECT_FLOAT_EQ(m_Audio->GetPan(voice), 1.0f);

    m_Audio->SetVolume(voice, -0.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(voice), 0.0f);
    EXPECT_FALSE(std::signbit(m_Audio->GetVolume(voice)));
}

// Starting a voice with PlayOptions follows the same bounds as SetVolume, SetPitch and SetPan:
// negative volume clamps to 0, non-positive pitch takes the default (1), non-spatialized pan
// clamps to [-1, 1], spatialized pan stays 0, and non-finite values take their defaults.
TEST_F(AudioVoiceControlTest, PlayOptionsSanitizeVolumePitchAndPanLikeSetters)
{
    constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInfinity = std::numeric_limits<float>::infinity();

    const Audio::AudioEmitterHandle negativeVolume = PlayStarted(LoopingPlayOptions(-1.0f, 1.0f, 0.0f));
    const Audio::AudioEmitterHandle negativeZeroVolume = PlayStarted(LoopingPlayOptions(-0.0f, 1.0f, 0.0f));
    const Audio::AudioEmitterHandle zeroVolume = PlayStarted(LoopingPlayOptions(0.0f, 1.0f, 0.0f));
    const Audio::AudioEmitterHandle halfVolume = PlayStarted(LoopingPlayOptions(0.5f, 1.0f, 0.0f));
    const Audio::AudioEmitterHandle nanVolume = PlayStarted(LoopingPlayOptions(kNan, 1.0f, 0.0f));

    EXPECT_FLOAT_EQ(m_Audio->GetVolume(negativeVolume), 0.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(negativeZeroVolume), 0.0f);
    EXPECT_FALSE(std::signbit(m_Audio->GetVolume(negativeZeroVolume)));
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(zeroVolume), 0.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(halfVolume), 0.5f);
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(nanVolume), 1.0f);

    const Audio::AudioEmitterHandle zeroPitch = PlayStarted(LoopingPlayOptions(1.0f, 0.0f, 0.0f));
    const Audio::AudioEmitterHandle negativePitch = PlayStarted(LoopingPlayOptions(1.0f, -2.0f, 0.0f));
    const Audio::AudioEmitterHandle halfPitch = PlayStarted(LoopingPlayOptions(1.0f, 0.5f, 0.0f));
    const Audio::AudioEmitterHandle doublePitch = PlayStarted(LoopingPlayOptions(1.0f, 2.0f, 0.0f));
    const Audio::AudioEmitterHandle nanPitch = PlayStarted(LoopingPlayOptions(1.0f, kNan, 0.0f));
    const Audio::AudioEmitterHandle infinitePitch = PlayStarted(LoopingPlayOptions(1.0f, kInfinity, 0.0f));

    EXPECT_FLOAT_EQ(m_Audio->GetPitch(zeroPitch), 1.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(negativePitch), 1.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(halfPitch), 0.5f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(doublePitch), 2.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(nanPitch), 1.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(infinitePitch), 1.0f);

    const Audio::AudioEmitterHandle panHigh = PlayStarted(LoopingPlayOptions(1.0f, 1.0f, 3.0f));
    const Audio::AudioEmitterHandle panLow = PlayStarted(LoopingPlayOptions(1.0f, 1.0f, -3.0f));
    const Audio::AudioEmitterHandle panNan = PlayStarted(LoopingPlayOptions(1.0f, 1.0f, kNan));

    EXPECT_FLOAT_EQ(m_Audio->GetPan(panHigh), 1.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPan(panLow), -1.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPan(panNan), 0.0f);

    const Audio::AudioEmitterHandle voice3D =
        m_Audio->Play3D(m_Clip, 0, GameEngine::Mathematics::WorldPosition{1.0, 0.0, 0.0},
                        GameEngine::Mathematics::Vector3{}, LoopingPlayOptions(-1.0f, -2.0f, 0.75f));
    ASSERT_TRUE(m_Audio->IsPlaying(voice3D));
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(voice3D), 0.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(voice3D), 1.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPan(voice3D), 0.0f);
}

// A non-finite volume, pitch or pan would make every sample of the mix non-finite (every
// voice, not only this one): the voice refuses it, keeps its value, and the mix stays finite.
TEST_F(AudioVoiceControlTest, NonFiniteValuesAreRefusedAndTheMixStaysFinite)
{
    std::atomic<std::uint64_t> samples{0};
    std::atomic<std::uint64_t> nonFinite{0};
    m_Audio->SetOutputCaptureCallback(
        [&](const float* data, std::uint32_t frameCount, std::uint32_t channels, std::uint32_t)
        {
            std::uint64_t bad = 0;
            for (std::uint64_t i = 0; i < std::uint64_t{frameCount} * channels; ++i)
                bad += std::isfinite(data[i]) ? 0 : 1;
            samples.fetch_add(std::uint64_t{frameCount} * channels, std::memory_order_relaxed);
            nonFinite.fetch_add(bad, std::memory_order_relaxed);
        });

    Audio::PlayOptions opts = LoopingOptions();
    opts.volume = std::numeric_limits<float>::quiet_NaN();
    const Audio::AudioEmitterHandle voice = PlayStarted(opts);
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(voice), 1.0f) << "a non-finite start volume takes the default";

    m_Audio->SetVolume(voice, 0.5f);
    m_Audio->SetPitch(voice, 1.25f);
    m_Audio->SetPan(voice, -0.25f);
    m_Audio->SetVolume(voice, std::numeric_limits<float>::quiet_NaN());
    m_Audio->SetVolume(voice, std::numeric_limits<float>::infinity());
    m_Audio->SetPitch(voice, std::numeric_limits<float>::infinity());
    m_Audio->SetPan(voice, std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(voice), 0.5f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(voice), 1.25f);
    EXPECT_FLOAT_EQ(m_Audio->GetPan(voice), -0.25f);

    const std::uint64_t before = samples.load();
    ASSERT_TRUE(UpdateUntil(*m_Audio, [&] { return samples.load() > before + 8192; }))
        << "the output callback carried no mix";
    m_Audio->SetOutputCaptureCallback(nullptr);
    EXPECT_EQ(nonFinite.load(), 0u);
}

TEST_F(AudioVoiceControlTest, SetPanLeavesSpatializedVoiceUntouched)
{
    const Audio::AudioEmitterHandle voice =
        m_Audio->Play3D(m_Clip, 0, GameEngine::Mathematics::WorldPosition{1.0, 0.0, 0.0},
                        GameEngine::Mathematics::Vector3{}, LoopingOptions());
    ASSERT_TRUE(m_Audio->IsPlaying(voice));

    m_Audio->SetPan(voice, 0.7f);

    EXPECT_FLOAT_EQ(m_Audio->GetPan(voice), 0.0f);
}

TEST_F(AudioVoiceControlTest, StaleHandleIsIgnored)
{
    const Audio::AudioEmitterHandle stale = PlayStarted(LoopingOptions());
    m_Audio->Stop(stale);

    // The next voice reuses the freed slot under a new version.
    const Audio::AudioEmitterHandle live = PlayStarted(LoopingOptions());
    ASSERT_EQ(live.Index(), stale.Index());

    m_Audio->SetVolume(stale, 0.5f);
    m_Audio->SetPitch(stale, 2.0f);
    m_Audio->SetPan(stale, 1.0f);
    m_Audio->Pause(stale);
    m_Audio->Resume(stale);

    EXPECT_FLOAT_EQ(m_Audio->GetVolume(stale), 0.0f);
    EXPECT_FALSE(m_Audio->IsPaused(stale));
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(live), 1.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(live), 1.0f);
    EXPECT_FLOAT_EQ(m_Audio->GetPan(live), 0.0f);
    EXPECT_FALSE(m_Audio->IsPaused(live));
    EXPECT_TRUE(m_Audio->IsPlaying(live));

    m_Audio->SetVolume(Audio::AudioEmitterHandle{}, 0.5f);
    m_Audio->Pause(Audio::AudioEmitterHandle{});
    EXPECT_FALSE(m_Audio->IsPaused(Audio::AudioEmitterHandle{}));
}

// One slot takes 256 sounds in a row: each sound ends before the next one plays. The handle of
// the first sound must stay stale while the 256th sound plays in its slot.
TEST_F(AudioVoiceControlTest, HandleOfEndedSoundStaysStaleAfter255ReusesOfItsSlot)
{
    constexpr int kSoundsThroughOneSlot = 256;

    const Audio::AudioEmitterHandle first = PlayStarted({});
    m_Audio->Stop(first);
    for (int sound = 2; sound < kSoundsThroughOneSlot; ++sound)
    {
        const Audio::AudioEmitterHandle ended = PlayStarted({});
        ASSERT_EQ(ended.Index(), first.Index()) << "the free list reuses the last slot freed";
        m_Audio->Stop(ended);
    }
    const Audio::AudioEmitterHandle newest = PlayStarted(LoopingOptions());
    ASSERT_EQ(newest.Index(), first.Index());

    EXPECT_FALSE(m_Audio->IsAlive(first)) << "the first sound's handle names the newest sound";
    m_Audio->SetVolume(first, 0.25f);
    m_Audio->Stop(first);
    EXPECT_TRUE(m_Audio->IsPlaying(newest)) << "a stop through the first sound's handle ended the newest sound";
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(newest), 1.0f);
}

// After its last version a slot stays in use and issues version 1: 0 names no voice.
TEST(AudioSlotVersion, SkipsZeroAfterTheLastVersion)
{
    constexpr std::uint32_t kLast = std::numeric_limits<std::uint32_t>::max();
    EXPECT_EQ(Audio::NextSlotVersion(1), 2u);
    EXPECT_EQ(Audio::NextSlotVersion(kLast - 1), kLast);
    EXPECT_EQ(Audio::NextSlotVersion(kLast), 1u);
}

// At the voice limit, a new sound stops the oldest sound that does not loop. The handle of the stopped sound is stale.
TEST_F(AudioVoiceControlTest, SoundAtTheVoiceLimitStopsTheOldestSoundThatDoesNotLoop)
{
    constexpr int kVoiceLimit = 32; // the fixture's maxVoices
    const Audio::AudioEmitterHandle oldestLoop = PlayStarted(LoopingOptions());
    const Audio::AudioEmitterHandle oneShot = PlayStarted({});
    m_Audio->Pause(oneShot); // a paused sound does not end by itself
    for (int voice = 2; voice < kVoiceLimit; ++voice)
        PlayStarted(LoopingOptions());

    const Audio::AudioEmitterHandle newest = PlayStarted(LoopingOptions());
    ASSERT_EQ(newest.Index(), oneShot.Index()) << "the sound that does not loop stops first";
    EXPECT_FALSE(m_Audio->IsAlive(oneShot)) << "the stopped sound's handle names the newest sound";
    EXPECT_TRUE(m_Audio->IsAlive(oldestLoop));
}

// The voice that a new sound stops at the voice limit is named in one warning, with the limit.
TEST_F(AudioVoiceControlTest, AVoiceStoppedAtTheVoiceLimitIsLoggedOnceWithItsClipAndTheLimit)
{
    constexpr int kVoiceLimit = 32; // the fixture's maxVoices
    for (int voice = 0; voice < kVoiceLimit; ++voice)
        PlayStarted(LoopingOptions());

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        PlayStarted(LoopingOptions());
        Logger::Log::Flush();
    }
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "voice limit"), 1u);
    const std::string line = GameEngine::TestLog::FirstLineContaining(lines, "voice limit");
    EXPECT_NE(line.find(m_ClipAsset->GetName()), std::string::npos) << line;
    EXPECT_NE(line.find(std::to_string(kVoiceLimit)), std::string::npos) << line;
}

// A play call that returns an invalid handle logs one warning with the reason: audio did not start,
// or no voice can be taken (a voice limit of 0).
TEST(AudioPlayRefusal, APlayThatStartsNoVoiceLogsOneLineWithTheReason)
{
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    AudioAsset clipAsset(GUID::Generate(), std::filesystem::path("play-refusal-tone.wav"));
    ASSERT_TRUE(clipAsset.LoadFromData(AudioTestSupport::MakeTestToneWav()));

    EXPECT_FALSE(audio.Play3D(clipAsset.GetGUID(), 0, {}, {}).IsValid());
    EXPECT_FALSE(audio.Play3D(audio.ResolveClip(clipAsset), 0, {}, {}).IsValid());
    Logger::Log::Flush();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "Play3D failed - AudioSystem not initialized"), 2u);

    Audio::AudioSystemConfig config{};
    config.maxVoices = 0;
    config.output = Audio::AudioOutput::Silent;
    ASSERT_TRUE(audio.Initialize(config));
    const Audio::AudioClipHandle clip = audio.ResolveClip(clipAsset);
    EXPECT_FALSE(audio.Play2D(clip).IsValid());
    EXPECT_FALSE(audio.Play3D(clip, 0, {}, {}).IsValid());
    EXPECT_FALSE(audio.Play3D(Audio::AudioClipHandle{}, 0, {}, {}).IsValid());
    Logger::Log::Flush();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "Play3D failed - invalid clip handle"), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "Play2D failed - no voice slot (the voice limit is 0)"), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "Play3D failed - no voice slot (the voice limit is 0)"), 1u);
    audio.Shutdown();
}

// A streamed clip with no frames gives a looping voice nothing to loop, and the mixer stops it. The
// voice ends with one warning that names the clip, instead of staying alive and silent.
TEST_F(AudioVoiceControlTest, ALoopingVoiceWhoseClipHasNoFramesEndsWithAWarning)
{
    AudioAsset emptyAsset(GUID::Generate(), std::filesystem::path("empty-stream-tone.wav"));
    AudioAsset::RuntimeSettings settings{};
    settings.loadPolicy = GameEngine::AudioLoadPolicy::Stream;
    ASSERT_TRUE(emptyAsset.LoadFromDataWithRuntimeSettings(
        GameEngine::ByteBuffer::CopyOf(AudioTestSupport::MakeTestToneWav(/*frameCount=*/0)), settings));

    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_Audio->ResolveClip(emptyAsset), LoopingOptions());
    ASSERT_TRUE(m_Audio->IsAlive(voice));

    EXPECT_TRUE(UpdateUntil(*m_Audio, [&] { return !m_Audio->IsAlive(voice); }))
        << "the looping voice stays alive and silent";
    Logger::Log::Flush();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "a looping voice of clip 'empty-stream-tone' ended"), 1u);
}

// A clip whose asset is loaded but cannot fill it (a WAV with no frames) warns once, not on each
// update. A new asset for the clip warns once more.
TEST_F(AudioVoiceControlTest, AClipWhoseAssetCannotFillItWarnsOnceForEachAsset)
{
    constexpr int kUpdates = 60;
    const GUID guid = GUID::Generate();
    m_Assets->RegisterLoadedAsset(guid, MakeUnfillableAsset(guid));
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);

    ASSERT_TRUE(m_Audio->ResolveClip(guid).IsValid());
    for (int update = 0; update < kUpdates; ++update)
        m_Audio->Update(kDt);
    Logger::Log::Flush();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "FillFromAudioAsset"), 1u);

    m_Assets->RegisterLoadedAsset(guid, MakeUnfillableAsset(guid));
    for (int update = 0; update < kUpdates; ++update)
        m_Audio->Update(kDt);
    Logger::Log::Flush();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "FillFromAudioAsset"), 2u);
}

TEST_F(AudioVoiceControlTest, DestroyedClipStopsOnlyItsOwnVoices)
{
    ExpectClipEventStopsOnlyItsOwnVoices(GameEngine::AssetEventType::AssetDestroyed);
}

TEST_F(AudioVoiceControlTest, ReloadedClipStopsOnlyItsOwnVoices)
{
    ExpectClipEventStopsOnlyItsOwnVoices(GameEngine::AssetEventType::AssetReloaded);
}

TEST_F(AudioVoiceControlTest, PauseKeepsVoiceAliveAndResumePlaysIt)
{
    const Audio::AudioEmitterHandle voice = PlayStarted(LoopingOptions());

    m_Audio->Pause(voice);
    for (int i = 0; i < 4; ++i)
        m_Audio->Update(kDt);

    EXPECT_TRUE(m_Audio->IsAlive(voice));
    EXPECT_TRUE(m_Audio->IsPaused(voice));
    EXPECT_FALSE(m_Audio->IsPlaying(voice));

    m_Audio->Resume(voice);

    EXPECT_FALSE(m_Audio->IsPaused(voice));
    EXPECT_TRUE(m_Audio->IsPlaying(voice));
}

TEST_F(AudioVoiceControlTest, PausedOneShotIsNotReclaimedAndFinishesAfterResume)
{
    const Audio::AudioEmitterHandle paused = PlayStarted({});
    const Audio::AudioEmitterHandle control = PlayStarted({});
    m_Audio->Pause(paused);

    // The control one-shot running out proves the clip's length has passed
    // and the reaper has run.
    ASSERT_TRUE(UpdateUntil(*m_Audio, [&] { return !m_Audio->IsAlive(control); }))
        << "the unpaused one-shot never finished";
    EXPECT_TRUE(m_Audio->IsAlive(paused)) << "a paused voice was reclaimed as finished";
    EXPECT_TRUE(m_Audio->IsPaused(paused));

    m_Audio->Resume(paused);
    EXPECT_TRUE(m_Audio->IsPlaying(paused));
    EXPECT_TRUE(UpdateUntil(*m_Audio, [&] { return !m_Audio->IsAlive(paused); }))
        << "the resumed one-shot never finished";
}

TEST_F(AudioVoiceControlTest, OneShotPausedAtItsEndIsKeptUntilResumedThenReclaimed)
{
    const Audio::AudioEmitterHandle paused = PlayStarted({});
    const Audio::AudioEmitterHandle control = PlayStarted({});

    // No Update while both run out: neither is reaped before the pause.
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    m_Audio->Pause(paused);
    m_Audio->Update(kDt);

    ASSERT_FALSE(m_Audio->IsAlive(control)) << "the clip had not reached its end yet";
    EXPECT_TRUE(m_Audio->IsAlive(paused)) << "a paused voice was reclaimed as finished";

    m_Audio->Resume(paused);
    EXPECT_FALSE(m_Audio->IsPlaying(paused)) << "a finished one-shot restarted on resume";
    m_Audio->Update(kDt);
    EXPECT_FALSE(m_Audio->IsAlive(paused));
}

// Pending voices: the clip's load is in flight on a one-worker job system
// whose worker is held by a gate job, so voices on it stay pending until the
// gate opens.
class AudioPendingVoiceControlTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_HeldLoad.Start("audio_pending_voice"));

        m_Audio = std::make_unique<Audio::AudioSystem>(m_HeldLoad.Assets());
        Audio::AudioSystemConfig config{};
        config.maxVoices = 32;
        config.output = Audio::AudioOutput::Silent; // voices advance on the null backend; no device
        if (!m_Audio->Initialize(config))
            GTEST_SKIP() << "no audio backend available (miniaudio engine init failed)";

        m_Clip = m_Audio->ResolveClip(m_HeldLoad.ClipGuid());
        ASSERT_TRUE(m_Clip.IsValid());
    }

    void TearDown() override
    {
        m_HeldLoad.OpenGate();
        m_Audio.reset();
        m_HeldLoad.Stop();
    }

    void OpenGate() { m_HeldLoad.OpenGate(); }

    Audio::AudioEmitterHandle PlayPending(const Audio::PlayOptions& opts)
    {
        const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_Clip, opts);
        EXPECT_TRUE(m_Audio->IsAlive(voice));
        EXPECT_FALSE(m_Audio->IsPlaying(voice)) << "the clip's load is held, so the voice is pending";
        return voice;
    }

    AudioTestSupport::HeldClipLoad m_HeldLoad;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    Audio::AudioClipHandle m_Clip{};
};

TEST_F(AudioPendingVoiceControlTest, SettersOnPendingVoiceApplyWhenItStarts)
{
    const Audio::AudioEmitterHandle voice = PlayPending(LoopingOptions());

    m_Audio->SetVolume(voice, 0.3f);
    m_Audio->SetPitch(voice, 0.8f);
    m_Audio->SetPan(voice, 0.4f);
    EXPECT_FLOAT_EQ(m_Audio->GetVolume(voice), 0.3f);

    OpenGate();
    ASSERT_TRUE(UpdateUntil(*m_Audio, [&] { return m_Audio->IsPlaying(voice); }))
        << "the pending voice never started";

    EXPECT_FLOAT_EQ(m_Audio->GetVolume(voice), 0.3f);
    EXPECT_FLOAT_EQ(m_Audio->GetPitch(voice), 0.8f);
    EXPECT_FLOAT_EQ(m_Audio->GetPan(voice), 0.4f);
}

TEST_F(AudioPendingVoiceControlTest, PendingVoiceSanitizesPlayOptionsBeforeAndAfterStart)
{
    constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInfinity = std::numeric_limits<float>::infinity();

    struct PendingCase
    {
        const char* Label;
        Audio::AudioEmitterHandle Voice;
        float ExpectedVolume;
        float ExpectedPitch;
        float ExpectedPan;
    };

    const Audio::AudioEmitterHandle pendingNegativeZeroVolume =
        PlayPending(LoopingPlayOptions(-0.0f, 1.0f, 0.0f));

    const Audio::AudioEmitterHandle pending3D =
        m_Audio->Play3D(m_Clip, 0, GameEngine::Mathematics::WorldPosition{1.0, 0.0, 0.0},
                        GameEngine::Mathematics::Vector3{}, LoopingPlayOptions(-1.0f, -2.0f, 0.75f));
    ASSERT_TRUE(m_Audio->IsAlive(pending3D));
    ASSERT_FALSE(m_Audio->IsPlaying(pending3D));

    Audio::PlayOptions spatialized2DOpts = LoopingPlayOptions(-1.0f, 0.0f, 0.75f);
    spatialized2DOpts.spatialized = true;
    const Audio::AudioEmitterHandle pendingSpatialized2D = PlayPending(spatialized2DOpts);

    const PendingCase cases[] = {
        {"negative volume", PlayPending(LoopingPlayOptions(-1.0f, 1.0f, 0.0f)), 0.0f, 1.0f, 0.0f},
        {"negative zero volume", pendingNegativeZeroVolume, 0.0f, 1.0f, 0.0f},
        {"zero volume", PlayPending(LoopingPlayOptions(0.0f, 1.0f, 0.0f)), 0.0f, 1.0f, 0.0f},
        {"half volume", PlayPending(LoopingPlayOptions(0.5f, 1.0f, 0.0f)), 0.5f, 1.0f, 0.0f},
        {"NaN volume", PlayPending(LoopingPlayOptions(kNan, 1.0f, 0.0f)), 1.0f, 1.0f, 0.0f},
        {"zero pitch", PlayPending(LoopingPlayOptions(1.0f, 0.0f, 0.0f)), 1.0f, 1.0f, 0.0f},
        {"negative pitch", PlayPending(LoopingPlayOptions(1.0f, -2.0f, 0.0f)), 1.0f, 1.0f, 0.0f},
        {"half pitch", PlayPending(LoopingPlayOptions(1.0f, 0.5f, 0.0f)), 1.0f, 0.5f, 0.0f},
        {"double pitch", PlayPending(LoopingPlayOptions(1.0f, 2.0f, 0.0f)), 1.0f, 2.0f, 0.0f},
        {"NaN pitch", PlayPending(LoopingPlayOptions(1.0f, kNan, 0.0f)), 1.0f, 1.0f, 0.0f},
        {"+inf pitch", PlayPending(LoopingPlayOptions(1.0f, kInfinity, 0.0f)), 1.0f, 1.0f, 0.0f},
        {"pan above 1", PlayPending(LoopingPlayOptions(1.0f, 1.0f, 3.0f)), 1.0f, 1.0f, 1.0f},
        {"pan below -1", PlayPending(LoopingPlayOptions(1.0f, 1.0f, -3.0f)), 1.0f, 1.0f, -1.0f},
        {"NaN pan", PlayPending(LoopingPlayOptions(1.0f, 1.0f, kNan)), 1.0f, 1.0f, 0.0f},
        {"3D pending voice", pending3D, 0.0f, 1.0f, 0.0f},
        {"spatialized 2D pending voice", pendingSpatialized2D, 0.0f, 1.0f, 0.0f},
    };

    for (const PendingCase& testCase : cases)
    {
        SCOPED_TRACE(std::string("pending: ") + testCase.Label);
        EXPECT_FLOAT_EQ(m_Audio->GetVolume(testCase.Voice), testCase.ExpectedVolume);
        EXPECT_FLOAT_EQ(m_Audio->GetPitch(testCase.Voice), testCase.ExpectedPitch);
        EXPECT_FLOAT_EQ(m_Audio->GetPan(testCase.Voice), testCase.ExpectedPan);
    }
    EXPECT_FALSE(std::signbit(m_Audio->GetVolume(pendingNegativeZeroVolume)));

    OpenGate();
    for (const PendingCase& testCase : cases)
    {
        SCOPED_TRACE(std::string("started: ") + testCase.Label);
        ASSERT_TRUE(UpdateUntil(*m_Audio, [this, &testCase] { return m_Audio->IsPlaying(testCase.Voice); }))
            << "the pending voice never started";
        EXPECT_FLOAT_EQ(m_Audio->GetVolume(testCase.Voice), testCase.ExpectedVolume);
        EXPECT_FLOAT_EQ(m_Audio->GetPitch(testCase.Voice), testCase.ExpectedPitch);
        EXPECT_FLOAT_EQ(m_Audio->GetPan(testCase.Voice), testCase.ExpectedPan);
    }
    EXPECT_FALSE(std::signbit(m_Audio->GetVolume(pendingNegativeZeroVolume)));
}

TEST_F(AudioPendingVoiceControlTest, PausedPendingVoiceStartsOnlyWhenResumed)
{
    const Audio::AudioEmitterHandle paused = PlayPending(LoopingOptions());
    const Audio::AudioEmitterHandle control = PlayPending(LoopingOptions());
    m_Audio->Pause(paused);

    OpenGate();
    ASSERT_TRUE(UpdateUntil(*m_Audio, [&] { return m_Audio->IsPlaying(control); }))
        << "the unpaused pending voice never started";
    EXPECT_TRUE(m_Audio->IsAlive(paused));
    EXPECT_TRUE(m_Audio->IsPaused(paused));
    EXPECT_FALSE(m_Audio->IsPlaying(paused)) << "a paused pending voice started";

    m_Audio->Resume(paused);
    m_Audio->Update(kDt);

    EXPECT_TRUE(m_Audio->IsPlaying(paused));
}
