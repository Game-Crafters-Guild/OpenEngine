#pragma once

// The Audio script API: play 2D and 3D clips, control live voices, adjust mixer bus volumes,
// read bus meter levels, and mute master output. Every marked declaration generates into the C#
// Audio binding; native code calls the same functions on the main thread.

#include "AssetCore/GUID.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <cstdint>
#include <span>

namespace GameEngine::Audio
{
class AudioSystem;
} // namespace GameEngine::Audio

namespace GameEngine::Audio::Script
{

/// Mixer bus that a voice routes to and whose volume and meter level can be read.
// @ge-script
enum class AudioBus : std::uint16_t
{
    Master = 0,
    Music = 1,
    SFX = 2,
    UI = 3,
    VO = 4,
    Aux = 5,
};

/// Distance attenuation curve of a spatialized voice.
// @ge-script
enum class AudioAttenuationModel : std::uint8_t
{
    None = 0,
    Inverse = 1,
    Linear = 2,
    Exponential = 3,
};

/// Identifies a playing or pending audio voice. A default handle has Version 0 and names no voice.
/// Reusing a freed slot advances Version so a handle from an ended voice stays stale.
// @ge-script
struct AudioVoiceHandle
{
    /// Zero-based slot index in the voice pool.
    std::uint32_t Index = 0u;
    /// Slot generation when the voice was created; 0 means no voice.
    std::uint32_t Version = 0u;
};

/// Distance attenuation settings of a spatialized voice; 2D voices ignore them.
/// Distances are in world units from the listener.
// @ge-script
struct AudioFalloff
{
    /// Attenuation curve applied between MinDistance and MaxDistance.
    AudioAttenuationModel Model = AudioAttenuationModel::Inverse;
    /// Distance inside which the voice plays at full volume; must be finite and greater than 0.
    float MinDistance = 1.0f;
    /// Distance past which attenuation holds constant; raised to at least MinDistance.
    float MaxDistance = 10000.0f;
    /// Steepness multiplier for the attenuation curve; clamped to at least 0.
    float Rolloff = 1.0f;
};

/// Options that configure a voice when Play2D or Play3D starts it.
// @ge-script
struct AudioPlayOptions
{
    /// Linear gain multiplier, at least 0; non-finite values use 1.
    float Volume = 1.0f;
    /// Playback rate multiplier where 1 is the recording's own rate; non-positive and non-finite values use 1.
    float Pitch = 1.0f;
    /// Stereo pan from -1 (left) to 1 (right), clamped; non-finite values use 0; non-spatialized voices only.
    float Pan = 0.0f;
    /// True to repeat the clip until stopped.
    bool Loop = false;
    /// True to spatialize a voice started through Play2D.
    bool Spatialized = false;
    /// Mixer bus that receives the voice; unrecognized values route to Master.
    AudioBus Bus = AudioBus::Master;
    /// Distance attenuation curve and distances; applies to spatialized voices only.
    AudioFalloff Falloff{};
};

/// Starts a clip without a world position (for music or interface audio) and returns its voice
/// handle. Returns an invalid handle (Version 0) when clip is empty or audio cannot start a voice.
// @ge-script @ge-context
AudioVoiceHandle Play2D(AudioSystem& audio, const GUID& clip, const AudioPlayOptions& options = {});

/// Starts a spatialized clip at position (world meters) moving at velocity (meters per second).
/// Returns an invalid handle (Version 0) when clip is empty or audio cannot start a voice.
// @ge-script @ge-context
AudioVoiceHandle Play3D(AudioSystem& audio, const GUID& clip, const Mathematics::WorldPosition& position,
                        const Mathematics::Vector3& velocity, const AudioPlayOptions& options = {});

/// Moves a live or pending voice to position (world meters) with velocity (meters per second).
/// Does nothing for an invalid or stale handle.
// @ge-script @ge-context
void SetEmitter3D(AudioSystem& audio, AudioVoiceHandle voice, const Mathematics::WorldPosition& position,
                  const Mathematics::Vector3& velocity);

/// Stops a voice and frees its slot. Does nothing for an invalid or stale handle.
// @ge-script @ge-context
void Stop(AudioSystem& audio, AudioVoiceHandle voice);

/// True while voice refers to a live pending, playing, or paused voice.
// @ge-script @ge-context
bool IsAlive(AudioSystem& audio, AudioVoiceHandle voice);

/// True while voice is actively playing audio; false while pending, paused, or ended.
// @ge-script @ge-context
bool IsPlaying(AudioSystem& audio, AudioVoiceHandle voice);

/// Sets a voice's linear gain; a change ramps over 8 ms, and the start volume does not ramp. Negative values clamp to 0; non-finite values and stale handles are ignored.
// @ge-script @ge-context
void SetVolume(AudioSystem& audio, AudioVoiceHandle voice, float linearVolume);

/// Sets a voice's playback rate multiplier where 1 is the original rate.
/// Non-positive values, non-finite values, and stale handles are ignored.
// @ge-script @ge-context
void SetPitch(AudioSystem& audio, AudioVoiceHandle voice, float pitch);

/// Sets stereo pan from -1 (left) to 1 (right), clamped, for non-spatialized voices.
/// Spatialized voices, non-finite values, and stale handles are ignored.
// @ge-script @ge-context
void SetPan(AudioSystem& audio, AudioVoiceHandle voice, float pan);

/// Returns a voice's current linear volume, or 0 for an invalid or stale handle.
// @ge-script @ge-context
float GetVolume(AudioSystem& audio, AudioVoiceHandle voice);

/// Returns a voice's current playback rate multiplier, or 0 for an invalid or stale handle.
// @ge-script @ge-context
float GetPitch(AudioSystem& audio, AudioVoiceHandle voice);

/// Returns a voice's current stereo pan in [-1, 1], or 0 for an invalid or stale handle.
// @ge-script @ge-context
float GetPan(AudioSystem& audio, AudioVoiceHandle voice);

/// The gain of one output channel, as GetVoiceChannelGains writes it.
// @ge-script
struct AudioChannelGain
{
    /// Linear gain: 1 plays the clip at its recorded level on this channel, and 0 is silence.
    float Gain = 0.0f;
};

/// Writes the gain of voice on each output channel (volume x distance gain x pan; no bus volume or mute) and returns
/// the channel count (stereo: 0 left, 1 right), or 0 for a stale handle. A pending, paused or not yet mixed voice reads 0.
/// A playing voice reads the volume and pan set now and the channel gains of the last mixed block: each value is at most one block old (about 11 ms at 48 kHz).
// @ge-script @ge-context
std::int32_t GetVoiceChannelGains(AudioSystem& audio, AudioVoiceHandle voice, std::span<AudioChannelGain> gains);

/// Pauses a voice while keeping its playback position and slot alive.
/// A pending voice paused before its clip loads waits until resumed.
// @ge-script @ge-context
void Pause(AudioSystem& audio, AudioVoiceHandle voice);

/// Resumes a paused voice from its paused position.
/// A one-shot that reached its end before pausing is reclaimed instead of restarting.
// @ge-script @ge-context
void Resume(AudioSystem& audio, AudioVoiceHandle voice);

/// True when voice names a live voice that is currently paused.
// @ge-script @ge-context
bool IsPaused(AudioSystem& audio, AudioVoiceHandle voice);

/// Sets the distance falloff of a spatialized voice after sanitizing out-of-range values.
/// Ignores 2D voices, stale handles, and falloffs whose MinDistance is not finite and above 0.
// @ge-script @ge-context
void SetFalloff(AudioSystem& audio, AudioVoiceHandle voice, const AudioFalloff& falloff);

/// Returns the sanitized distance falloff of a spatialized voice, or default falloff settings
/// for a 2D voice or an invalid or stale handle.
// @ge-script @ge-context
AudioFalloff GetFalloff(AudioSystem& audio, AudioVoiceHandle voice);

/// Returns the number of currently alive voices (pending, playing, or paused).
// @ge-script @ge-context
std::uint32_t GetAliveVoiceCount(AudioSystem& audio);

/// Sets a mixer bus's linear volume in [0, 1], clamped.
/// Ignores unrecognized bus values and non-finite volumes.
// @ge-script @ge-context
void SetBusVolume(AudioSystem& audio, AudioBus bus, float linearVolume);

/// Returns a mixer bus's linear volume in [0, 1], or 0 for an unrecognized bus value.
// @ge-script @ge-context
float GetBusVolume(AudioSystem& audio, AudioBus bus);

/// Returns a mixer bus's meter peak level in [0, 1], or 0 for an unrecognized bus value.
/// The Master meter reads 0 while speaker output is muted.
// @ge-script @ge-context
float GetBusMeterLevel(AudioSystem& audio, AudioBus bus);

/// Silences all speaker output without stopping voices, changing bus volumes, or muting output capture.
/// In the editor, this mute is separate from the Audio Enabled toggle: it cannot unmute speakers that the
/// toggle muted, and it clears when play mode ends.
// @ge-script @ge-context
void SetMasterMuted(AudioSystem& audio, bool muted);

/// True while script master output mute is active (independent of the editor's Audio Enabled toggle).
// @ge-script @ge-context
bool IsMasterMuted(AudioSystem& audio);

} // namespace GameEngine::Audio::Script
