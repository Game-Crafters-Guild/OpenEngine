// A looping AudioEmitter whose clip cannot play (failed, or no frames) does not start a voice each
// frame; it tries again when the clip GUID, the enabled state or the clip's load count changes.
// A real AudioSystem on the Silent output; each frame runs the emitter system, then the audio system.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "Audio/AudioSystem.h"
#include "Components/Audio/AudioEmitter.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Audio/Systems/AudioEmitterSystem.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"

#include "AudioHeldClipLoad.h"
#include "AudioOutputProbe.h"
#include "AudioTestTone.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using GameEngine::AssetManager;
using GameEngine::AudioAsset;
using GameEngine::GUID;
using GameEngine::Components::AudioEmitter;
using GameEngine::Engine::Audio::AudioEmitterSystem;
namespace ECS = GameEngine::ECS;
namespace Audio = GameEngine::Audio;

namespace
{

constexpr float kDt = 0.016f;
constexpr int kFrames = 60;
// Each frame waits this long, so the null backend mixes between frames as a device does.
constexpr std::chrono::milliseconds kFrameTime{16};
constexpr std::chrono::milliseconds kBlockTimeout{3000};
constexpr std::uint32_t kVoiceLimit = 32;
constexpr const char* kEmptyClipEnded = "a looping voice of clip 'empty-stream-tone' ended";
constexpr const char* kFailedClipRefused = "Cannot play clip - state is Failed";
constexpr const char* kClipWentAway = "can no longer play";

std::shared_ptr<AudioAsset> MakeToneClip(const GUID& guid)
{
    auto asset = std::make_shared<AudioAsset>(guid, std::filesystem::path("retry-tone.wav"));
    EXPECT_TRUE(asset->LoadFromData(AudioTestSupport::MakeTestToneWav()));
    return asset;
}

// A streamed clip with no frames: a looping voice of it ends after two empty reads.
std::shared_ptr<AudioAsset> MakeEmptyClip()
{
    auto asset = std::make_shared<AudioAsset>(GUID::Generate(), std::filesystem::path("empty-stream-tone.wav"));
    AudioAsset::RuntimeSettings settings{};
    settings.loadPolicy = GameEngine::AudioLoadPolicy::Stream;
    EXPECT_TRUE(asset->LoadFromDataWithRuntimeSettings(
        GameEngine::ByteBuffer::CopyOf(AudioTestSupport::MakeTestToneWav(/*frameCount=*/0)), settings));
    return asset;
}

} // namespace

class AudioEmitterRetryTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        m_System.reset();
        m_World.reset();
        m_Audio.reset();
        m_HeldLoad.Stop();
    }

    void StartAudio(AssetManager& assets, std::uint32_t maxVoices)
    {
        m_Audio = std::make_unique<Audio::AudioSystem>(assets);
        Audio::AudioSystemConfig config{};
        config.maxVoices = maxVoices;
        config.output = Audio::AudioOutput::Silent;
        ASSERT_TRUE(m_Audio->Initialize(config));
        m_World = std::make_unique<ECS::World>();
        m_World->EnableLifecycleEvents<AudioEmitter>();
        m_System = std::make_unique<AudioEmitterSystem>(m_Audio.get());
    }

    ECS::EntityHandle CreateLoopingEmitter(const GUID& clip, float volume = 0.0f)
    {
        AudioEmitter emitter{};
        emitter.clipGuid.Set(clip);
        emitter.spatialized = false;
        emitter.loop = true;
        emitter.playOnStart = true;
        emitter.volume = volume;
        return m_World->CreateHandle(emitter);
    }

    void RunFrames(int count)
    {
        for (int frame = 0; frame < count; ++frame)
        {
            m_World->SwapLifecycleEvents();
            m_System->Update(*m_World, kDt);
            m_Audio->Update(kDt);
            std::this_thread::sleep_for(kFrameTime);
        }
    }

    void DispatchClipEvent(GameEngine::AssetEventType eventType, const GUID& clip)
    {
        const GameEngine::AssetEvent event(eventType, clip, GameEngine::AssetType::Audio, {});
        m_Assets.GetEventDispatcher().DispatchEvent(event);
    }

    // A failed clip: the asset is destroyed after the clip resolves, and no asset is registered.
    GUID MakeFailedClip(const std::shared_ptr<AudioAsset>& asset)
    {
        EXPECT_TRUE(m_Audio->ResolveClip(*asset).IsValid());
        DispatchClipEvent(GameEngine::AssetEventType::AssetDestroyed, asset->GetGUID());
        m_Audio->Update(0.0f);
        EXPECT_FALSE(m_Audio->GetClipLoadStatus(m_Audio->ResolveClip(asset->GetGUID())).CanPlay);
        return asset->GetGUID();
    }

    std::size_t CountLines(const char* text)
    {
        Logger::Log::Flush();
        return GameEngine::TestLog::CountLinesContaining(m_Lines, text);
    }

    AssetManager m_Assets;
    // Declared before m_Audio: an AudioSystem on its AssetManager goes first.
    AudioTestSupport::HeldClipLoad m_HeldLoad;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    std::unique_ptr<ECS::World> m_World;
    std::unique_ptr<AudioEmitterSystem> m_System;
    std::vector<std::string> m_Lines;
};

TEST_F(AudioEmitterRetryTest, ALoopingEmitterOnAClipWithNoFramesLogsOneWarningIn60Frames)
{
    StartAudio(m_Assets, kVoiceLimit);
    const std::shared_ptr<AudioAsset> empty = MakeEmptyClip();
    ASSERT_TRUE(m_Audio->ResolveClip(*empty).IsValid());
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);

    (void)CreateLoopingEmitter(empty->GetGUID());
    RunFrames(kFrames);

    EXPECT_EQ(CountLines(kEmptyClipEnded), 1u);
    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 0u);
}

TEST_F(AudioEmitterRetryTest, ALoopingEmitterOnAClipThatFailedToLoadLogsOneWarningIn60Frames)
{
    StartAudio(m_Assets, kVoiceLimit);
    const std::shared_ptr<AudioAsset> tone = MakeToneClip(GUID::Generate());
    const GUID failed = MakeFailedClip(tone);
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);

    (void)CreateLoopingEmitter(failed);
    RunFrames(kFrames);

    EXPECT_EQ(CountLines(kFailedClipRefused), 1u);
    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 0u);
}

// A hot reload fills the clip that gave no frames: the held emitter starts with no call from the game.
TEST_F(AudioEmitterRetryTest, AHotReloadThatFillsTheClipStartsTheHeldEmitter)
{
    StartAudio(m_Assets, kVoiceLimit);
    const std::shared_ptr<AudioAsset> empty = MakeEmptyClip();
    ASSERT_TRUE(m_Audio->ResolveClip(*empty).IsValid());
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);
    (void)CreateLoopingEmitter(empty->GetGUID());
    RunFrames(kFrames);
    ASSERT_EQ(m_Audio->GetAliveVoiceCount(), 0u);

    m_Assets.RegisterLoadedAsset(empty->GetGUID(), MakeToneClip(empty->GetGUID()));
    DispatchClipEvent(GameEngine::AssetEventType::AssetReloaded, empty->GetGUID());
    RunFrames(2);

    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 1u) << "the emitter did not start after the reload";
    EXPECT_EQ(CountLines(kEmptyClipEnded), 1u);
}

// The failed clip recovers when its asset is loaded later: the held emitter starts.
TEST_F(AudioEmitterRetryTest, AFailedClipThatRecoversStartsTheHeldEmitter)
{
    StartAudio(m_Assets, kVoiceLimit);
    const std::shared_ptr<AudioAsset> tone = MakeToneClip(GUID::Generate());
    const GUID failed = MakeFailedClip(tone);
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);
    (void)CreateLoopingEmitter(failed);
    RunFrames(2);
    ASSERT_EQ(m_Audio->GetAliveVoiceCount(), 0u);

    m_Assets.RegisterLoadedAsset(failed, tone);
    RunFrames(2);

    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 1u) << "the emitter did not start after the clip recovered";
    EXPECT_EQ(CountLines(kFailedClipRefused), 1u);
}

// A new clip GUID releases the hold, also when the new clip's load count equals the held one.
TEST_F(AudioEmitterRetryTest, ANewClipGuidStartsTheHeldEmitter)
{
    StartAudio(m_Assets, kVoiceLimit);
    const std::shared_ptr<AudioAsset> empty = MakeEmptyClip();
    const std::shared_ptr<AudioAsset> tone = MakeToneClip(GUID::Generate());
    const Audio::AudioClipHandle emptyClip = m_Audio->ResolveClip(*empty);
    const Audio::AudioClipHandle toneClip = m_Audio->ResolveClip(*tone);
    ASSERT_EQ(m_Audio->GetClipLoadStatus(toneClip).LoadCount, m_Audio->GetClipLoadStatus(emptyClip).LoadCount);
    const ECS::EntityHandle entity = CreateLoopingEmitter(empty->GetGUID());
    RunFrames(kFrames);
    ASSERT_EQ(m_Audio->GetAliveVoiceCount(), 0u);

    m_World->GetComponentForWrite<AudioEmitter>(entity)->clipGuid.Set(tone->GetGUID());
    RunFrames(2);

    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 1u) << "the emitter did not start on its new clip";
}

// Turning the emitter off and on again releases the hold: it tries once more and logs once more.
TEST_F(AudioEmitterRetryTest, TurningTheHeldEmitterOffAndOnTriesAgain)
{
    StartAudio(m_Assets, kVoiceLimit);
    const std::shared_ptr<AudioAsset> tone = MakeToneClip(GUID::Generate());
    const GUID failed = MakeFailedClip(tone);
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);
    const ECS::EntityHandle entity = CreateLoopingEmitter(failed);
    RunFrames(2);
    ASSERT_EQ(CountLines(kFailedClipRefused), 1u);

    ECS::Entity(m_World.get(), entity).SetEnabled<AudioEmitter>(false);
    RunFrames(2);
    ECS::Entity(m_World.get(), entity).SetEnabled<AudioEmitter>(true);
    RunFrames(10);

    EXPECT_EQ(CountLines(kFailedClipRefused), 2u);
}

// A clip that goes away under a playing emitter logs one warning; a clip with no voice logs none.
TEST_F(AudioEmitterRetryTest, AClipDestroyedUnderAPlayingEmitterLogsOneWarning)
{
    StartAudio(m_Assets, kVoiceLimit);
    const std::shared_ptr<AudioAsset> tone = MakeToneClip(GUID::Generate());
    const std::shared_ptr<AudioAsset> unplayed = MakeToneClip(GUID::Generate());
    ASSERT_TRUE(m_Audio->ResolveClip(*tone).IsValid());
    ASSERT_TRUE(m_Audio->ResolveClip(*unplayed).IsValid());
    (void)CreateLoopingEmitter(tone->GetGUID());
    RunFrames(2);
    ASSERT_EQ(m_Audio->GetAliveVoiceCount(), 1u);
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);

    DispatchClipEvent(GameEngine::AssetEventType::AssetDestroyed, unplayed->GetGUID());
    DispatchClipEvent(GameEngine::AssetEventType::AssetDestroyed, tone->GetGUID());
    RunFrames(kFrames);

    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 0u);
    EXPECT_EQ(CountLines(kClipWentAway), 1u);
    EXPECT_EQ(CountLines("clip 'retry-tone' can no longer play (Audio asset destroyed)"), 1u);
}

// A hot reload that finds no loaded asset under a playing emitter logs one warning.
TEST_F(AudioEmitterRetryTest, AFailedHotReloadUnderAPlayingEmitterLogsOneWarning)
{
    StartAudio(m_Assets, kVoiceLimit);
    const std::shared_ptr<AudioAsset> tone = MakeToneClip(GUID::Generate());
    ASSERT_TRUE(m_Audio->ResolveClip(*tone).IsValid());
    (void)CreateLoopingEmitter(tone->GetGUID());
    RunFrames(2);
    ASSERT_EQ(m_Audio->GetAliveVoiceCount(), 1u);
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);

    DispatchClipEvent(GameEngine::AssetEventType::AssetReloaded, tone->GetGUID());
    RunFrames(kFrames);

    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 0u);
    EXPECT_EQ(CountLines(kClipWentAway), 1u);
}

// A clip that can play is not held: a looping voice stopped at the voice limit starts again on the
// next frame, and stops the oldest one-shot to do so.
TEST_F(AudioEmitterRetryTest, ALoopingVoiceStoppedAtTheVoiceLimitStartsAgain)
{
    StartAudio(m_Assets, /*maxVoices=*/1);
    const std::shared_ptr<AudioAsset> tone = MakeToneClip(GUID::Generate());
    const Audio::AudioClipHandle clip = m_Audio->ResolveClip(*tone);
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);
    (void)CreateLoopingEmitter(tone->GetGUID());
    RunFrames(1);
    ASSERT_EQ(m_Audio->GetAliveVoiceCount(), 1u);

    const Audio::AudioEmitterHandle oneShot = m_Audio->Play2D(clip);
    ASSERT_TRUE(m_Audio->IsAlive(oneShot)) << "the one-shot did not take the emitter's voice";
    RunFrames(1);

    EXPECT_FALSE(m_Audio->IsAlive(oneShot)) << "the emitter did not start again";
    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 1u);
    EXPECT_EQ(CountLines("the voice limit (1) is reached"), 2u);
}

// A clip that is still loading gives a pending voice: the emitter waits for it, and the voice
// plays when the load ends, with no warning.
TEST_F(AudioEmitterRetryTest, AnEmitterOnAClipStillLoadingStartsWhenItIsReadyWithNoWarning)
{
    ASSERT_TRUE(m_HeldLoad.Start("audio_emitter_retry"));
    StartAudio(m_HeldLoad.Assets(), kVoiceLimit);
    GameEngine::TestLog::ScopedEngineLogCapture capture(&m_Lines, Logger::LogLevel::Warning);
    (void)CreateLoopingEmitter(m_HeldLoad.ClipGuid(), /*volume=*/1.0f);
    RunFrames(4);
    ASSERT_EQ(m_Audio->GetAliveVoiceCount(), 1u) << "the emitter has no pending voice";

    m_HeldLoad.OpenGate();
    const Audio::AudioClipHandle clip = m_Audio->ResolveClip(m_HeldLoad.ClipGuid());
    const auto deadline = std::chrono::steady_clock::now() + kBlockTimeout;
    while (!m_Audio->GetClipLoadStatus(clip).CanPlay && std::chrono::steady_clock::now() < deadline)
        RunFrames(1);
    ASSERT_TRUE(m_Audio->GetClipLoadStatus(clip).CanPlay) << "the held load did not end";
    RunFrames(2);

    auto probe = std::make_shared<AudioTestSupport::OutputProbe>();
    m_Audio->SetOutputCaptureCallback(
        [probe](const float* samples, std::uint32_t frames, std::uint32_t channels, std::uint32_t)
        { probe->OnBlock(samples, frames, channels); });
    EXPECT_TRUE(probe->WaitForBlocks(8, kBlockTimeout));
    m_Audio->SetOutputCaptureCallback(nullptr);

    EXPECT_GT(probe->MaxPeak.load(), 0.0f) << "the emitter's voice is not in the mix";
    EXPECT_EQ(m_Audio->GetAliveVoiceCount(), 1u);
    EXPECT_EQ(CountLines("Audio:"), 0u);
}
