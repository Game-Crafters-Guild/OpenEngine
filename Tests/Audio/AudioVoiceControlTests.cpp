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
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"

#include "AudioSlotVersion.h"
#include "AudioTestTone.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <thread>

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

Audio::PlayOptions LoopingOptions()
{
    Audio::PlayOptions opts{};
    opts.loop = true;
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
        m_Gate = m_GateOpen.get_future().share();
        m_JobSystem = std::make_unique<JobSystem::WorkStealingThreadPool>(1);
        m_JobSystem->Submit([gate = m_Gate] { gate.wait(); });

        m_ReadQueue = std::make_unique<GameEngine::FileSystem::FileReadQueue>(*m_JobSystem);
        m_Assets = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Assets->Initialize(m_ReadQueue.get()));

        m_Audio = std::make_unique<Audio::AudioSystem>(*m_Assets);
        Audio::AudioSystemConfig config{};
        config.maxVoices = 32;
        config.output = Audio::AudioOutput::Silent; // voices advance on the null backend; no device
        if (!m_Audio->Initialize(config))
            GTEST_SKIP() << "no audio backend available (miniaudio engine init failed)";

        m_Dir = GameEngine::TestUtils::MakeUniqueTempDirectory("audio_pending_voice");
        std::filesystem::create_directories(m_Dir);
        const std::filesystem::path path = m_Dir / "pending-tone.wav";
        const auto wav = AudioTestSupport::MakeTestToneWav();
        {
            std::ofstream file(path, std::ios::binary);
            file.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
        }

        GameEngine::AssetMetadata metadata;
        metadata.Guid = m_Assets->GetRegistry().GetOrCreateAssetGUID(path);
        metadata.Path = path;
        metadata.Name = path.stem().string();
        metadata.Extension = path.extension().string();
        metadata.Type = GameEngine::AssetType::Audio;
        metadata.FileSize = wav.size();
        metadata.LastModified = std::filesystem::last_write_time(path);
        m_Assets->GetRegistry().RegisterAssetMetadata(metadata);

        m_Clip = m_Audio->ResolveClip(metadata.Guid);
        ASSERT_TRUE(m_Clip.IsValid());
    }

    void TearDown() override
    {
        OpenGate();
        m_Audio.reset();
        if (m_Assets)
            m_Assets->Shutdown();
        m_Assets.reset();
        m_ReadQueue.reset();
        if (m_JobSystem)
            m_JobSystem->Shutdown();
        m_JobSystem.reset();
        if (!m_Dir.empty())
        {
            std::error_code ec;
            std::filesystem::remove_all(m_Dir, ec);
        }
    }

    void OpenGate()
    {
        if (m_GateOpened)
            return;
        m_GateOpened = true;
        m_GateOpen.set_value();
    }

    Audio::AudioEmitterHandle PlayPending(const Audio::PlayOptions& opts)
    {
        const Audio::AudioEmitterHandle voice = m_Audio->Play2D(m_Clip, opts);
        EXPECT_TRUE(m_Audio->IsAlive(voice));
        EXPECT_FALSE(m_Audio->IsPlaying(voice)) << "the clip's load is held, so the voice is pending";
        return voice;
    }

    std::promise<void> m_GateOpen;
    std::shared_future<void> m_Gate;
    bool m_GateOpened = false;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_JobSystem;
    std::unique_ptr<GameEngine::FileSystem::FileReadQueue> m_ReadQueue;
    std::unique_ptr<AssetManager> m_Assets;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    std::filesystem::path m_Dir;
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
