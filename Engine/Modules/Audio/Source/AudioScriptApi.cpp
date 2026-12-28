#include "Audio/AudioScriptApi.h"

#include "Audio/AudioSystem.h"
#include "Logger/Logger.h"
#include "Types/InlineVector.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace GameEngine::Audio::Script
{
namespace
{

// The fix that the warning of a play call with no clip states.
constexpr const char* kSetTheClip = "Pass the GUID of an audio clip.";

// The channel gains of a 7.1 output read with no allocation.
constexpr std::size_t kInlineOutputChannels = 8;

using NativeAttenuationModel = GameEngine::Audio::AudioAttenuationModel;
using NativeFalloff = GameEngine::Audio::AudioFalloff;
using NativePlayOptions = GameEngine::Audio::PlayOptions;

static_assert(static_cast<std::uint16_t>(AudioBus::Master) == 0u);
static_assert(static_cast<std::uint16_t>(AudioBus::Music) == 1u);
static_assert(static_cast<std::uint16_t>(AudioBus::SFX) == 2u);
static_assert(static_cast<std::uint16_t>(AudioBus::UI) == 3u);
static_assert(static_cast<std::uint16_t>(AudioBus::VO) == 4u);
static_assert(static_cast<std::uint16_t>(AudioBus::Aux) == 5u);

static_assert(static_cast<std::uint8_t>(AudioAttenuationModel::None) ==
              static_cast<std::uint8_t>(NativeAttenuationModel::None));
static_assert(static_cast<std::uint8_t>(AudioAttenuationModel::Inverse) ==
              static_cast<std::uint8_t>(NativeAttenuationModel::Inverse));
static_assert(static_cast<std::uint8_t>(AudioAttenuationModel::Linear) ==
              static_cast<std::uint8_t>(NativeAttenuationModel::Linear));
static_assert(static_cast<std::uint8_t>(AudioAttenuationModel::Exponential) ==
              static_cast<std::uint8_t>(NativeAttenuationModel::Exponential));
static_assert(static_cast<std::uint8_t>(NativeAttenuationModel::Exponential) == 3u,
              "AudioAttenuationModel last value differs; update AudioScriptApi.h.");

// No default case: a new enumerator on a native or script enum fails the build until mapped.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(error : 4062)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
#endif

constexpr bool IsValidBus(AudioBus bus)
{
    switch (bus)
    {
    case AudioBus::Master:
    case AudioBus::Music:
    case AudioBus::SFX:
    case AudioBus::UI:
    case AudioBus::VO:
    case AudioBus::Aux:
        return true;
    }
    return false;
}

constexpr AudioBusId ToNativeBus(AudioBus bus)
{
    switch (bus)
    {
    case AudioBus::Master:
        return 0u;
    case AudioBus::Music:
        return 1u;
    case AudioBus::SFX:
        return 2u;
    case AudioBus::UI:
        return 3u;
    case AudioBus::VO:
        return 4u;
    case AudioBus::Aux:
        return 5u;
    }
    return 0u;
}

constexpr NativeAttenuationModel ToNativeAttenuationModel(AudioAttenuationModel model)
{
    switch (model)
    {
    case AudioAttenuationModel::None:
        return NativeAttenuationModel::None;
    case AudioAttenuationModel::Inverse:
        return NativeAttenuationModel::Inverse;
    case AudioAttenuationModel::Linear:
        return NativeAttenuationModel::Linear;
    case AudioAttenuationModel::Exponential:
        return NativeAttenuationModel::Exponential;
    }
    return NativeAttenuationModel::Inverse;
}

constexpr AudioAttenuationModel FromNativeAttenuationModel(NativeAttenuationModel model)
{
    switch (model)
    {
    case NativeAttenuationModel::None:
        return AudioAttenuationModel::None;
    case NativeAttenuationModel::Inverse:
        return AudioAttenuationModel::Inverse;
    case NativeAttenuationModel::Linear:
        return AudioAttenuationModel::Linear;
    case NativeAttenuationModel::Exponential:
        return AudioAttenuationModel::Exponential;
    }
    return AudioAttenuationModel::Inverse;
}

#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

constexpr AudioEmitterHandle ToNativeHandle(AudioVoiceHandle voice)
{
    return AudioEmitterHandle(voice.Index, voice.Version);
}

constexpr AudioVoiceHandle FromNativeHandle(AudioEmitterHandle handle)
{
    return AudioVoiceHandle{handle.Index(), handle.Version()};
}

constexpr NativeFalloff ToNativeFalloff(const AudioFalloff& falloff)
{
    NativeFalloff nativeFalloff{};
    nativeFalloff.model = ToNativeAttenuationModel(falloff.Model);
    nativeFalloff.minDistance = falloff.MinDistance;
    nativeFalloff.maxDistance = falloff.MaxDistance;
    nativeFalloff.rolloff = falloff.Rolloff;
    return nativeFalloff;
}

constexpr AudioFalloff FromNativeFalloff(const NativeFalloff& falloff)
{
    AudioFalloff scriptFalloff{};
    scriptFalloff.Model = FromNativeAttenuationModel(falloff.model);
    scriptFalloff.MinDistance = falloff.minDistance;
    scriptFalloff.MaxDistance = falloff.maxDistance;
    scriptFalloff.Rolloff = falloff.rolloff;
    return scriptFalloff;
}

constexpr NativePlayOptions ToNativePlayOptions(const AudioPlayOptions& options)
{
    NativePlayOptions nativeOptions{};
    nativeOptions.volume = options.Volume;
    nativeOptions.pitch = options.Pitch;
    nativeOptions.pan = options.Pan;
    nativeOptions.loop = options.Loop;
    nativeOptions.spatialized = options.Spatialized;
    nativeOptions.bus = ToNativeBus(options.Bus);
    nativeOptions.falloff = ToNativeFalloff(options.Falloff);
    return nativeOptions;
}

static_assert(sizeof(AudioVoiceHandle) == 8);
static_assert(alignof(AudioVoiceHandle) == 4);
static_assert(AudioVoiceHandle{}.Index == 0u);
static_assert(AudioVoiceHandle{}.Version == 0u);
static_assert(!ToNativeHandle(AudioVoiceHandle{}).IsValid());

static_assert(sizeof(NativeFalloff) == 16,
              "Audio::AudioFalloff size differs; update AudioScriptApi.h and converters.");
static_assert(sizeof(AudioFalloff) == sizeof(NativeFalloff),
              "Script AudioFalloff size differs from Audio::AudioFalloff.");
static_assert(FromNativeAttenuationModel(NativeFalloff{}.model) == AudioFalloff{}.Model);
static_assert(AudioFalloff{}.MinDistance == NativeFalloff{}.minDistance);
static_assert(AudioFalloff{}.MaxDistance == NativeFalloff{}.maxDistance);
static_assert(AudioFalloff{}.Rolloff == NativeFalloff{}.rolloff);

static_assert(sizeof(NativePlayOptions) == 32,
              "Audio::PlayOptions size differs; update AudioScriptApi.h and converters.");
static_assert(sizeof(AudioPlayOptions) == sizeof(NativePlayOptions),
              "Script AudioPlayOptions size differs from Audio::PlayOptions.");
static_assert(AudioPlayOptions{}.Volume == NativePlayOptions{}.volume);
static_assert(AudioPlayOptions{}.Pitch == NativePlayOptions{}.pitch);
static_assert(AudioPlayOptions{}.Pan == NativePlayOptions{}.pan);
static_assert(AudioPlayOptions{}.Loop == NativePlayOptions{}.loop);
static_assert(AudioPlayOptions{}.Spatialized == NativePlayOptions{}.spatialized);
static_assert(ToNativeBus(AudioPlayOptions{}.Bus) == NativePlayOptions{}.bus);
static_assert(FromNativeAttenuationModel(NativePlayOptions{}.falloff.model) == AudioPlayOptions{}.Falloff.Model);
static_assert(AudioPlayOptions{}.Falloff.MinDistance == NativePlayOptions{}.falloff.minDistance);
static_assert(AudioPlayOptions{}.Falloff.MaxDistance == NativePlayOptions{}.falloff.maxDistance);
static_assert(AudioPlayOptions{}.Falloff.Rolloff == NativePlayOptions{}.falloff.rolloff);

} // namespace

AudioVoiceHandle Play2D(AudioSystem& audio, const GUID& clip, const AudioPlayOptions& options)
{
    if (clip.IsNull())
    {
        Logger::Log::Warning("Audio: Play2D failed - no clip is set (the clip GUID is null). {}", kSetTheClip);
        return AudioVoiceHandle{};
    }
    return FromNativeHandle(audio.Play2D(clip, ToNativePlayOptions(options)));
}

AudioVoiceHandle Play3D(AudioSystem& audio, const GUID& clip, const Mathematics::WorldPosition& position,
                        const Mathematics::Vector3& velocity, const AudioPlayOptions& options)
{
    if (clip.IsNull())
    {
        Logger::Log::Warning("Audio: Play3D failed - no clip is set (the clip GUID is null). {}", kSetTheClip);
        return AudioVoiceHandle{};
    }
    return FromNativeHandle(audio.Play3D(clip, 0u, position, velocity, ToNativePlayOptions(options)));
}

void SetEmitter3D(AudioSystem& audio, AudioVoiceHandle voice, const Mathematics::WorldPosition& position,
                  const Mathematics::Vector3& velocity)
{
    audio.SetEmitter3D(ToNativeHandle(voice), 0u, position, velocity);
}

void Stop(AudioSystem& audio, AudioVoiceHandle voice)
{
    audio.Stop(ToNativeHandle(voice));
}

bool IsAlive(AudioSystem& audio, AudioVoiceHandle voice)
{
    return audio.IsAlive(ToNativeHandle(voice));
}

bool IsPlaying(AudioSystem& audio, AudioVoiceHandle voice)
{
    return audio.IsPlaying(ToNativeHandle(voice));
}

void SetVolume(AudioSystem& audio, AudioVoiceHandle voice, float linearVolume)
{
    audio.SetVolume(ToNativeHandle(voice), linearVolume);
}

void SetPitch(AudioSystem& audio, AudioVoiceHandle voice, float pitch)
{
    audio.SetPitch(ToNativeHandle(voice), pitch);
}

void SetPan(AudioSystem& audio, AudioVoiceHandle voice, float pan)
{
    audio.SetPan(ToNativeHandle(voice), pan);
}

float GetVolume(AudioSystem& audio, AudioVoiceHandle voice)
{
    return audio.GetVolume(ToNativeHandle(voice));
}

float GetPitch(AudioSystem& audio, AudioVoiceHandle voice)
{
    return audio.GetPitch(ToNativeHandle(voice));
}

float GetPan(AudioSystem& audio, AudioVoiceHandle voice)
{
    return audio.GetPan(ToNativeHandle(voice));
}

std::int32_t GetVoiceChannelGains(AudioSystem& audio, AudioVoiceHandle voice, std::span<AudioChannelGain> gains)
{
    InlineVector<float, kInlineOutputChannels> nativeGains;
    nativeGains.Resize(gains.size(), 0.0f);
    const std::uint32_t channels = audio.GetVoiceChannelGains(ToNativeHandle(voice), nativeGains);
    const std::size_t written = std::min<std::size_t>(gains.size(), channels);
    for (std::size_t channel = 0; channel < written; ++channel)
        gains[channel].Gain = nativeGains[channel];
    return static_cast<std::int32_t>(channels);
}

void Pause(AudioSystem& audio, AudioVoiceHandle voice)
{
    audio.Pause(ToNativeHandle(voice));
}

void Resume(AudioSystem& audio, AudioVoiceHandle voice)
{
    audio.Resume(ToNativeHandle(voice));
}

bool IsPaused(AudioSystem& audio, AudioVoiceHandle voice)
{
    return audio.IsPaused(ToNativeHandle(voice));
}

void SetFalloff(AudioSystem& audio, AudioVoiceHandle voice, const AudioFalloff& falloff)
{
    audio.SetFalloff(ToNativeHandle(voice), ToNativeFalloff(falloff));
}

AudioFalloff GetFalloff(AudioSystem& audio, AudioVoiceHandle voice)
{
    return FromNativeFalloff(audio.GetFalloff(ToNativeHandle(voice)));
}

std::uint32_t GetAliveVoiceCount(AudioSystem& audio)
{
    const std::size_t count = audio.GetAliveVoiceCount();
    constexpr std::size_t kMaxCount = std::numeric_limits<std::uint32_t>::max();
    return count > kMaxCount ? std::numeric_limits<std::uint32_t>::max() : static_cast<std::uint32_t>(count);
}

void SetBusVolume(AudioSystem& audio, AudioBus bus, float linearVolume)
{
    if (!IsValidBus(bus) || !std::isfinite(linearVolume))
        return;
    audio.SetBusVolume(ToNativeBus(bus), linearVolume);
}

float GetBusVolume(AudioSystem& audio, AudioBus bus)
{
    if (!IsValidBus(bus))
        return 0.0f;
    return audio.GetBusVolume(ToNativeBus(bus));
}

float GetBusMeterLevel(AudioSystem& audio, AudioBus bus)
{
    if (!IsValidBus(bus))
        return 0.0f;
    return audio.GetBusMeterLevel(ToNativeBus(bus));
}

void SetMasterMuted(AudioSystem& audio, bool muted)
{
    audio.SetScriptMuted(muted);
}

bool IsMasterMuted(AudioSystem& audio)
{
    return audio.IsScriptMuted();
}

} // namespace GameEngine::Audio::Script
