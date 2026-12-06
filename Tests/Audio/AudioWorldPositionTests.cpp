// A sound is heard at its offset from listener 0, at the world origin and 300 km out. The tests read
// the output capture on the Silent output (AudioOutputProbe.h). A linear falloff from kFalloffStart to
// kFalloffEnd lowers the level by 1 percent for each millimeter, so the level gives the distance.

#include <gtest/gtest.h>

#include "AudioOutputProbe.h"
#include "AudioTestTone.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "Audio/AudioSystem.h"
#include "Components/Audio/AudioEmitter.h"
#include "Components/Audio/AudioListener.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Audio/Systems/AudioEmitterSystem.h"
#include "ECSModules/Audio/Systems/AudioListenerSystem.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>

using GameEngine::AssetManager;
using GameEngine::AudioAsset;
using GameEngine::GUID;
using GameEngine::Components::AudioEmitter;
using GameEngine::Components::AudioListener;
using GameEngine::Components::WorldTransform;
using GameEngine::Engine::Audio::AudioEmitterSystem;
using GameEngine::Engine::Audio::AudioListenerSystem;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
namespace ECS = GameEngine::ECS;
namespace Audio = GameEngine::Audio;

namespace
{

constexpr float kDt = 0.016f;
// 300 km out, two adjacent 32-bit values are 31.25 mm apart.
constexpr double kFarOut = 300000.0;
// The listener's offset from the layout's base on X and Z, and the sound's distance from the
// listener. 300 km out the two 32-bit values round apart: the listener's down by 14 mm, the
// sound's up by 14.25 mm.
constexpr double kListenerOffset = 0.014;
constexpr double kListenerHeight = 1.7;
constexpr float kSoundDistance = 0.503f;
constexpr float kFalloffStart = 0.45f;
constexpr float kFalloffEnd = 0.55f;
// Inside kFalloffStart: the voice plays at its full level.
constexpr float kReferenceDistance = 0.25f;
constexpr float kDistanceTolerance = 0.001f;
// Blocks discarded after a move, so that a block mixed before it and the gain's smoothing do not count.
constexpr std::uint64_t kSettleBlocks = 4;
// 16 blocks of 512 frames hold the tone's whole repeat (1200 output frames) several times.
constexpr std::uint64_t kMeasureBlocks = 16;
constexpr auto kBlockWaitTimeout = std::chrono::seconds(3);
constexpr std::uint32_t kStereo = 2;

const Vector3 kAhead{0.0f, 0.0f, 1.0f};
const Vector3 kToTheRight{1.0f, 0.0f, 0.0f};

struct Level
{
    float Left = 0.0f;
    float Right = 0.0f;

    float Loudest() const { return std::max(Left, Right); }
};

WorldPosition ListenerPositionAt(double base)
{
    return WorldPosition{base + kListenerOffset, kListenerHeight, base + kListenerOffset};
}

} // namespace

class AudioWorldPositionTest : public ::testing::Test
{
  protected:
    void TearDown() override
    {
        if (m_Audio)
        {
            m_Audio->SetOutputCaptureCallback(nullptr);
            m_Audio->Shutdown();
        }
    }

    // Starts the system on the Silent output with `listenerCount` listeners, installs the probe and
    // loads the tone. Returns why the instrument did not start, or nullptr when it is ready.
    const char* StartAudio(std::uint32_t listenerCount)
    {
        m_Assets = std::make_unique<AssetManager>();
        m_Audio = std::make_unique<Audio::AudioSystem>(*m_Assets);
        Audio::AudioSystemConfig config{};
        config.maxVoices = 8;
        config.maxListeners = listenerCount;
        config.output = Audio::AudioOutput::Silent;
        if (!m_Audio->Initialize(config))
            return "the audio system did not initialize on the Silent output";
        m_Audio->SetOutputCaptureCallback(
            [probe = &m_Probe](const float* samples, std::uint32_t frames, std::uint32_t channels, std::uint32_t)
            { probe->OnBlock(samples, frames, channels); });
        if (!m_Probe.WaitForBlocks(1, kBlockWaitTimeout))
            return "the output capture never fired on the null backend";
        if (m_Probe.Channels.load() != kStereo)
            return "the Silent output is not stereo, so the probe cannot tell left from right";

        m_ClipGuid = GUID::Generate();
        m_Clip = std::make_shared<AudioAsset>(m_ClipGuid, std::filesystem::path("audio-world-position-tone.wav"));
        EXPECT_TRUE(m_Clip->LoadFromData(AudioTestSupport::MakeTestToneWav()));
        EXPECT_TRUE(m_Audio->ResolveClip(*m_Clip).IsValid());

        m_World = std::make_unique<ECS::World>();
        m_World->EnableLifecycleEvents<AudioEmitter>();
        m_Listeners = std::make_unique<AudioListenerSystem>(m_Audio.get());
        m_Emitters = std::make_unique<AudioEmitterSystem>(m_Audio.get());
        return nullptr;
    }

    ECS::EntityHandle CreateListener(std::uint8_t listenerIndex)
    {
        AudioListener listener{};
        listener.listenerIndex = listenerIndex;
        return m_World->CreateHandle(listener, WorldTransform{});
    }

    // A looping spatialized emitter whose level tells its distance (the file comment).
    ECS::EntityHandle CreateEmitter()
    {
        AudioEmitter emitter{};
        emitter.clipGuid.Set(m_ClipGuid);
        emitter.spatialized = true;
        emitter.loop = true;
        emitter.attenuation = GameEngine::Components::AudioEmitterAttenuation::Linear;
        emitter.minDistance = kFalloffStart;
        emitter.maxDistance = kFalloffEnd;
        emitter.rolloff = 1.0f;
        return m_World->CreateHandle(emitter, WorldTransform{});
    }

    void MoveTo(ECS::EntityHandle entity, const WorldPosition& position)
    {
        m_World->GetComponentForWrite<WorldTransform>(entity)->Position = position;
    }

    // One frame: the listeners, then the emitters, as the engine's schedule orders them.
    void RunSystems()
    {
        m_World->SwapLifecycleEvents();
        m_Listeners->Update(*m_World, kDt);
        m_Emitters->Update(*m_World, kDt);
    }

    // The level of each channel over kMeasureBlocks blocks mixed after the last move settled.
    bool Measure(Level& outLevel)
    {
        if (!m_Probe.WaitForBlocks(kSettleBlocks, kBlockWaitTimeout))
            return false;
        m_Probe.ResetPeaks();
        if (!m_Probe.WaitForBlocks(kMeasureBlocks, kBlockWaitTimeout))
            return false;
        outLevel.Left = m_Probe.LeftPeak.load();
        outLevel.Right = m_Probe.RightPeak.load();
        return true;
    }

    // The distance at which the mixer heard a sound whose level is `level`, when the same voice
    // inside kFalloffStart, in the same direction, has the level `reference`.
    static float DistanceFromLevel(const Level& level, const Level& reference)
    {
        return kFalloffStart + (1.0f - level.Loudest() / reference.Loudest()) * (kFalloffEnd - kFalloffStart);
    }

    // Places `emitter` kSoundDistance from `listenerPosition` along `direction` and returns the
    // distance that the mixer heard; `outLevel` gets the level of each channel there.
    float HeardDistance(ECS::EntityHandle emitter, const WorldPosition& listenerPosition, const Vector3& direction,
                        Level& outLevel)
    {
        Level reference;
        MoveTo(emitter, listenerPosition + direction * kReferenceDistance);
        RunSystems();
        if (!Measure(reference) || reference.Loudest() <= 0.0f)
        {
            ADD_FAILURE() << "no level reached the capture for the sound inside the falloff's start";
            return -1.0f;
        }
        MoveTo(emitter, listenerPosition + direction * kSoundDistance);
        RunSystems();
        if (!Measure(outLevel))
        {
            ADD_FAILURE() << "the device stopped delivering output blocks";
            return -1.0f;
        }
        return DistanceFromLevel(outLevel, reference);
    }

    // Destruction order (reverse of declaration): systems, world, audio, assets.
    std::unique_ptr<AssetManager> m_Assets;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    std::unique_ptr<ECS::World> m_World;
    std::unique_ptr<AudioListenerSystem> m_Listeners;
    std::unique_ptr<AudioEmitterSystem> m_Emitters;
    AudioTestSupport::OutputProbe m_Probe;
    GUID m_ClipGuid;
    std::shared_ptr<AudioAsset> m_Clip;
};

TEST_F(AudioWorldPositionTest, ASoundAheadIsHeardAtItsDistanceAtTheOriginAnd300KilometersOut)
{
    if (const char* unavailable = StartAudio(/*listenerCount=*/1))
        FAIL() << unavailable;
    const ECS::EntityHandle listener = CreateListener(0);
    const ECS::EntityHandle emitter = CreateEmitter();

    for (const double base : {0.0, kFarOut})
    {
        SCOPED_TRACE(::testing::Message() << "layout base " << base << " m");
        MoveTo(listener, ListenerPositionAt(base));
        Level level;
        const float heard = HeardDistance(emitter, ListenerPositionAt(base), kAhead, level);
        EXPECT_NEAR(heard, kSoundDistance, kDistanceTolerance);
        EXPECT_NEAR(level.Left, level.Right, 0.01f * level.Loudest()) << "a sound straight ahead is equal in both ears";
    }
}

TEST_F(AudioWorldPositionTest, ASoundToTheRightIsHeardAtItsDistanceInTheRightEarAtTheOriginAnd300KilometersOut)
{
    if (const char* unavailable = StartAudio(/*listenerCount=*/1))
        FAIL() << unavailable;
    const ECS::EntityHandle listener = CreateListener(0);
    const ECS::EntityHandle emitter = CreateEmitter();

    for (const double base : {0.0, kFarOut})
    {
        SCOPED_TRACE(::testing::Message() << "layout base " << base << " m");
        MoveTo(listener, ListenerPositionAt(base));
        Level level;
        const float heard = HeardDistance(emitter, ListenerPositionAt(base), kToTheRight, level);
        EXPECT_NEAR(heard, kSoundDistance, kDistanceTolerance);
        EXPECT_GT(level.Right, 1.05f * level.Left) << "a sound on world +X is louder in the right ear";
    }
}

// A sound is heard from listener 0. A second listener, which stays at the world origin, does not
// change where the sound is.
TEST_F(AudioWorldPositionTest, ASecondListenerAtTheWorldOriginDoesNotMoveASoundAtTheOriginOr300KilometersOut)
{
    if (const char* unavailable = StartAudio(/*listenerCount=*/2))
        FAIL() << unavailable;
    const ECS::EntityHandle firstListener = CreateListener(0);
    CreateListener(1);
    const ECS::EntityHandle emitter = CreateEmitter();

    for (const double base : {0.0, kFarOut})
    {
        SCOPED_TRACE(::testing::Message() << "layout base " << base << " m");
        MoveTo(firstListener, ListenerPositionAt(base));
        Level level;
        const float heard = HeardDistance(emitter, ListenerPositionAt(base), kAhead, level);
        EXPECT_NEAR(heard, kSoundDistance, kDistanceTolerance);
    }
}

// A voice that nothing sets again after its start: when the listener goes from the world origin to
// 300 km out, beside the voice, the mixer gets the voice's place again.
TEST_F(AudioWorldPositionTest, AVoiceKeepsItsPlaceWhenTheListenerGoes300KilometersOut)
{
    if (const char* unavailable = StartAudio(/*listenerCount=*/1))
        FAIL() << unavailable;
    const ECS::EntityHandle listener = CreateListener(0);
    RunSystems();

    const WorldPosition listenerFarOut = ListenerPositionAt(kFarOut);
    const WorldPosition voicePosition = listenerFarOut + kAhead * kSoundDistance;
    Audio::PlayOptions options{};
    options.loop = true;
    options.falloff.model = Audio::AudioAttenuationModel::Linear;
    options.falloff.minDistance = kFalloffStart;
    options.falloff.maxDistance = kFalloffEnd;
    const Audio::AudioEmitterHandle voice = m_Audio->Play3D(m_ClipGuid, 0, voicePosition, Vector3{}, options);
    ASSERT_TRUE(m_Audio->IsPlaying(voice));

    Level reference;
    MoveTo(listener, voicePosition + kAhead * -kReferenceDistance);
    RunSystems();
    ASSERT_TRUE(Measure(reference));
    ASSERT_GT(reference.Loudest(), 0.0f) << "the voice inside the falloff's start must reach the capture";

    Level level;
    MoveTo(listener, listenerFarOut);
    RunSystems();
    ASSERT_TRUE(Measure(level));
    EXPECT_NEAR(DistanceFromLevel(level, reference), kSoundDistance, kDistanceTolerance);
}

// In one frame, listener 0 moves and turns 90 degrees about +Y, so it faces world +X. The mixer
// must get the new direction with the move: a sound on world +Z is then on the listener's left.
TEST_F(AudioWorldPositionTest, AListenerThatMovesAndTurnsInOneFrameHearsASoundOnItsNewLeft)
{
    if (const char* unavailable = StartAudio(/*listenerCount=*/1))
        FAIL() << unavailable;
    const ECS::EntityHandle listener = CreateListener(0);
    const ECS::EntityHandle emitter = CreateEmitter();
    MoveTo(listener, ListenerPositionAt(0.0));
    MoveTo(emitter, ListenerPositionAt(0.0) + kAhead * kReferenceDistance);
    RunSystems();

    const WorldPosition listenerFarOut = ListenerPositionAt(kFarOut);
    MoveTo(listener, listenerFarOut);
    const Quaternion turn = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), GameEngine::Mathematics::ToRadians(90.0f));
    m_World->GetComponentForWrite<WorldTransform>(listener)->Basis =
        GameEngine::Components::Transform::FromTRS(listenerFarOut, turn, Vector3(1.0f, 1.0f, 1.0f)).Basis;
    MoveTo(emitter, listenerFarOut + kAhead * kReferenceDistance);
    RunSystems();

    Level level;
    ASSERT_TRUE(Measure(level));
    ASSERT_GT(level.Loudest(), 0.0f) << "the voice inside the falloff's start must reach the capture";
    EXPECT_GT(level.Left, 1.05f * level.Right) << "a sound on world +Z is on the left of a listener that faces world +X";
}
