#include "Audio/AudioSystem.h"

#include "Audio/AudioDecoderConfig.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "AssetCore/AssetTypes.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/StringUtils.h"

#include "AudioSlotVersion.h"
#include "MiniaudioBackend.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <string_view>
#include <typeinfo>
#include <utility>
#include <vector>

namespace GameEngine::Audio
{

namespace
{
constexpr const char* kAudioOutputEnvVar = "GE_AUDIO_OUTPUT";

// Resolves the output for AudioSystem::Initialize. GE_AUDIO_OUTPUT=silent forces
// Silent; device or unset keeps configured. Any other value logs a warning.
AudioOutput ResolveAudioOutput(AudioOutput configured, const char* environmentValue)
{
    if (!environmentValue || environmentValue[0] == '\0')
        return configured;
    const std::string_view trimmed = TrimWhitespaceView(environmentValue);
    if (EqualsIgnoreCase(trimmed, "silent"))
        return AudioOutput::Silent;
    if (EqualsIgnoreCase(trimmed, "device"))
        return configured;
    Logger::Log::Warning(
        "Audio: {}='{}' is not an audio output; ignoring it and keeping the configured output. "
        "Recognized values: silent, device.",
        kAudioOutputEnvVar, environmentValue);
    return configured;
}

// The mixer's model for an engine model. miniaudio's own None model skips the whole spatializer
// (the pan, the doppler and the voice volume), so None is a linear curve that ApplyFalloff gives
// a rolloff of 0: a gain of 1 at every distance.
ma_attenuation_model ToMiniaudioModel(AudioAttenuationModel model)
{
    switch (model)
    {
    case AudioAttenuationModel::None:
    case AudioAttenuationModel::Linear:
        return ma_attenuation_model_linear;
    case AudioAttenuationModel::Exponential:
        return ma_attenuation_model_exponential;
    case AudioAttenuationModel::Inverse:
        break;
    }
    return ma_attenuation_model_inverse;
}

// The sanitizing rules documented on AudioFalloff.
AudioFalloff SanitizeFalloff(const AudioFalloff& falloff)
{
    const AudioFalloff defaults{};
    AudioFalloff out = falloff;
    if (out.model > AudioAttenuationModel::Exponential)
        out.model = defaults.model;
    out.maxDistance = std::isnan(falloff.maxDistance)
                          ? defaults.maxDistance
                          : std::min(falloff.maxDistance, std::numeric_limits<float>::max());
    out.maxDistance = std::max(out.maxDistance, out.minDistance);
    out.rolloff = std::isfinite(falloff.rolloff) ? std::max(falloff.rolloff, 0.0f) : defaults.rolloff;
    return out;
}

void ApplyFalloff(ma_sound& sound, const AudioFalloff& falloff)
{
    const AudioFalloff f = SanitizeFalloff(falloff);
    ma_sound_set_attenuation_model(&sound, ToMiniaudioModel(f.model));
    ma_sound_set_min_distance(&sound, f.minDistance);
    ma_sound_set_max_distance(&sound, f.maxDistance);
    ma_sound_set_rolloff(&sound, f.model == AudioAttenuationModel::None ? 0.0f : f.rolloff);
}

// A non-finite volume, pitch or pan makes every sample of the mix non-finite, not only the
// voice's. False, with a warning naming the voice, for such a value.
bool IsFiniteVoiceValue(float value, const char* what, std::uint32_t voiceIndex)
{
    if (std::isfinite(value))
        return true;
    Logger::Log::Warning("Audio: voice {} ignored a non-finite {} ({})", voiceIndex, what, value);
    return false;
}

// A falloff's minimum distance must be finite and above 0: full volume holds inside it, and
// at 0 the voice is silent from the first unit out (Inverse and Exponential divide by it).
// False, with a warning naming the voice, otherwise.
bool IsUsableMinDistance(float minDistance, std::uint32_t voiceIndex)
{
    if (std::isfinite(minDistance) && minDistance > 0.0f)
        return true;
    Logger::Log::Warning("Audio: voice {} ignored a falloff with minimum distance {}; it must be above 0", voiceIndex,
                         minDistance);
    return false;
}

// 0.0f comes first so -0.0f becomes +0.0f (std::max returns its first argument when equal).
float ClampVoiceVolume(float volume)
{
    return std::max(0.0f, volume);
}

bool IsUsablePitch(float pitch, std::uint32_t voiceIndex)
{
    return IsFiniteVoiceValue(pitch, "pitch", voiceIndex) && pitch > 0.0f;
}

float ClampVoicePan(float pan)
{
    return std::clamp(pan, -1.0f, 1.0f);
}

// PlayOptions as a voice keeps them: each value takes its setter's rule, and a non-finite value takes its default.
PlayOptions SanitizePlayOptions(const PlayOptions& opts, bool spatialized, std::uint32_t voiceIndex)
{
    const PlayOptions defaults{};
    PlayOptions out = opts;
    out.volume = IsFiniteVoiceValue(opts.volume, "volume", voiceIndex)
                     ? ClampVoiceVolume(opts.volume)
                     : defaults.volume;
    if (!IsUsablePitch(opts.pitch, voiceIndex))
        out.pitch = defaults.pitch;
    out.pan = (spatialized || !IsFiniteVoiceValue(opts.pan, "pan", voiceIndex))
                  ? defaults.pan
                  : ClampVoicePan(opts.pan);
    if (spatialized && !IsUsableMinDistance(opts.falloff.minDistance, voiceIndex))
        out.falloff.minDistance = defaults.falloff.minDistance;
    return out;
}
} // namespace

struct AudioSystem::Impl
{
    enum class ClipState : std::uint8_t
    {
        Empty = 0,
        Loading,
        ReadyPcm,
        ReadyEncoded,
        Failed
    };

    struct ClipSlot
    {
        std::uint32_t version = 1;
        bool alive = false;
        GUID guid{};
        std::string name; // the asset's name; empty until the clip's data is filled
        ClipState state = ClipState::Empty;
        std::string error;
        // Rises each time the data is filled and on each change into Failed (GetClipLoadStatus).
        std::uint32_t loadCount = 0;
        // Set when a looping voice of the clip ended because the clip gave no frames; cleared on a fill.
        bool gaveNoFrames = false;
        // The asset whose data did not fill the clip, after its one warning. The retry poll skips it.
        std::weak_ptr<Asset> unfillableAsset;

        // Async load (GUID path)
        std::optional<AssetFuture> future;

        // PCM path (owned storage; immutable while any voice plays)
        ma_format pcmFormat = ma_format_unknown;
        ma_uint32 channels = 0;
        ma_uint32 sampleRate = 0;
        ma_uint64 frameCount = 0;
        std::vector<float> pcmF32; // interleaved f32

        // Encoded path (owned storage; immutable while any voice plays)
        std::vector<std::uint8_t> encodedBytes;
    };

    // Sets the clip Failed. The load count rises only on the change into Failed: a retry that fails
    // again leaves the count as it was.
    static void MarkFailed(ClipSlot& c, std::string error)
    {
        if (c.state != ClipState::Failed)
            ++c.loadCount;
        c.state = ClipState::Failed;
        c.error = std::move(error);
    }

    // Counts a fill of the clip's data: a voice of it can be tried again.
    static void MarkFilled(ClipSlot& c)
    {
        ++c.loadCount;
        c.gaveNoFrames = false;
        c.unfillableAsset.reset();
    }

    // True when `asset` is the asset object that did not fill the clip.
    static bool IsUnfillableAsset(const ClipSlot& c, const SharedPtr<Asset>& asset)
    {
        return !c.unfillableAsset.owner_before(asset) && !asset.owner_before(c.unfillableAsset);
    }

    static bool FillFromAudioAsset(const AudioAsset& a, ClipSlot& c)
    {
        c.error.clear();
        c.pcmF32.clear();
        c.encodedBytes.clear();
        c.name = a.GetName();

        c.channels = static_cast<ma_uint32>(static_cast<int>(a.GetChannels()));
        c.sampleRate = static_cast<ma_uint32>(a.GetSampleRate());

        if (a.GetPCMFormat() == AudioPCMFormat::F32 && a.GetPCMFloatData() != nullptr && a.GetPCMFrameCount() > 0 && c.channels != 0)
        {
            const ma_uint64 frames = static_cast<ma_uint64>(a.GetPCMFrameCount());
            const size_t samples = static_cast<size_t>(frames * c.channels);

            c.pcmF32.resize(samples);
            std::memcpy(c.pcmF32.data(), a.GetPCMFloatData(), samples * sizeof(float));

            c.pcmFormat = ma_format_f32;
            c.frameCount = frames;
            c.state = AudioSystem::Impl::ClipState::ReadyPcm;
            MarkFilled(c);
            return true;
        }

        if (a.HasEncodedData() && a.GetEncodedData() != nullptr && a.GetEncodedDataSize() != 0)
        {
            c.encodedBytes.resize(static_cast<size_t>(a.GetEncodedDataSize()));
            std::memcpy(c.encodedBytes.data(), a.GetEncodedData(), c.encodedBytes.size());

            c.pcmFormat = ma_format_unknown;
            c.frameCount = 0;
            c.state = AudioSystem::Impl::ClipState::ReadyEncoded;
            MarkFilled(c);
            return true;
        }

        c.pcmFormat = ma_format_unknown;
        c.frameCount = 0;
        MarkFailed(c, "AudioAsset has no playable PCM or encoded data");
        return false;
    }

    enum class VoiceState : std::uint8_t
    {
        Empty = 0,
        Pending,
        Playing
    };

    enum class SourceType : std::uint8_t
    {
        None = 0,
        PcmBufferRef,
        Decoder
    };

    struct VoiceSlot
    {
        std::uint32_t version = 1;
        bool alive = false;
        VoiceState state = VoiceState::Empty;
        bool paused = false; // Pause(): a pending voice does not start, a playing one is stopped in place
        std::uint64_t startSeq = 0; // monotonically increasing when a voice begins playing (for simple priority/stealing)

        AudioClipHandle clip{};
        PlayOptions opts{};
        bool is3D = false;
        AudioWorldId world = 0;
        Mathematics::WorldPosition position;
        Mathematics::Vector3 velocity;

        SourceType sourceType = SourceType::None;

        // Miniaudio objects
        ma_sound sound{};
        bool soundInit = false;

        ma_audio_buffer_ref bufferRef{};
        bool bufferRefInit = false;

        ma_decoder decoder{};
        bool decoderInit = false;
    };

    // The live slot a handle names, or nullptr for an invalid or stale handle.
    VoiceSlot* FindVoice(AudioEmitterHandle emitter)
    {
        if (!emitter.IsValid() || emitter.Index() >= voices.size())
            return nullptr;
        VoiceSlot& v = voices[emitter.Index()];
        return (v.alive && v.version == emitter.Version()) ? &v : nullptr;
    }

    const VoiceSlot* FindVoice(AudioEmitterHandle emitter) const
    {
        return const_cast<Impl*>(this)->FindVoice(emitter);
    }

    // The live voice that started first, or none. A pending voice (startSeq 0) counts as the oldest.
    std::optional<std::uint32_t> FindOldestVoice(bool allowLooping) const
    {
        std::optional<std::uint32_t> oldest;
        std::uint64_t oldestStartSeq = std::numeric_limits<std::uint64_t>::max();
        for (std::uint32_t slot = 0; slot < voices.size(); ++slot)
        {
            const VoiceSlot& voice = voices[slot];
            if (!voice.alive || (!allowLooping && voice.opts.loop) || voice.startSeq >= oldestStartSeq)
                continue;
            oldestStartSeq = voice.startSeq;
            oldest = slot;
        }
        return oldest;
    }

    // The live clip slot a handle names, or nullptr for an invalid or stale handle.
    ClipSlot* FindClip(AudioClipHandle clip)
    {
        if (!clip.IsValid() || clip.Index() >= clips.size())
            return nullptr;
        ClipSlot& slot = clips[clip.Index()];
        return (slot.alive && slot.version == clip.Version()) ? &slot : nullptr;
    }

    const ClipSlot* FindClip(AudioClipHandle clip) const
    {
        return const_cast<Impl*>(this)->FindClip(clip);
    }

    // The name that a log line gives a clip: its asset's name, or its GUID before its data is filled.
    std::string ClipLabel(AudioClipHandle clip) const
    {
        if (!clip.IsValid() || clip.Index() >= clips.size())
            return "<none>";
        const ClipSlot& slot = clips[clip.Index()];
        return slot.name.empty() ? slot.guid.ToString() : slot.name;
    }

    // The one warning for voices that a destroy or a failed reload of their clip stopped.
    void WarnVoicesStoppedForFailedClip(AudioClipHandle clip) const
    {
        const ClipSlot* slot = FindClip(clip);
        Logger::Log::Warning("Audio: clip '{}' can no longer play ({}); its voices stopped. A looping AudioEmitter "
                             "on it starts again when the clip loads.",
                             ClipLabel(clip), slot ? slot->error : std::string("unknown"));
    }

    // Matches the MA_SOUND_FLAG_NO_SPATIALIZATION choice made when the sound starts.
    static bool IsSpatialized(const VoiceSlot& v) { return v.is3D || v.opts.spatialized; }

    // Hands a voice's place to the mixer: its offset from the audio origin, subtracted in 64-bit
    // and rounded once. The voice's sound must be initialized.
    void HandVoicePosition(VoiceSlot& voice)
    {
        const Mathematics::Vector3 offset = voice.position - audioOrigin;
        ma_sound_set_position(&voice.sound, offset.x, offset.y, offset.z);
    }

    // The listener whose position is the audio origin. The mixer hears every sound from it.
    static constexpr std::uint32_t kAudioOriginListener = 0;
    // The mixer's space is the world moved by this point, so the values it gets stay small near
    // the listener. Equal to the position of listener kAudioOriginListener.
    Mathematics::WorldPosition audioOrigin;
    // The last state of each listener, so that each can be handed again when the origin moves.
    std::vector<ListenerState> listeners;

    // Asset hot-reload integration (queue-only callback)
    std::mutex assetEventMutex;
    std::vector<GUID> pendingAudioReloads;
    std::vector<GUID> pendingAudioDestroys;
    uint32 assetCallbackHandle = 0;

    FlatMap<GUID, AudioClipHandle> guidToClip;
    std::vector<ClipSlot> clips;

    std::vector<VoiceSlot> voices;
    std::vector<std::uint32_t> freeVoices;
    std::uint64_t nextVoiceStartSeq = 1;
};

AudioSystem::AudioSystem(AssetManager& assets)
    : m_Assets(&assets)
{
    m_Impl = std::make_unique<Impl>();
}

AudioSystem::~AudioSystem()
{
    Shutdown();
}

bool AudioSystem::Initialize(const AudioSystemConfig& config)
{
    if (m_Initialized)
    {
        return true;
    }

    m_Config = config;
    m_Config.output = ResolveAudioOutput(config.output, std::getenv(kAudioOutputEnvVar));

    m_Backend = std::make_unique<MiniaudioBackend>();
    if (!m_Backend->Initialize(m_Config))
    {
        Logger::Log::Warning("AudioSystem: backend init failed; audio disabled");
        m_Backend.reset();
        m_Initialized = false;
        return false;
    }

    m_Initialized = true;
    ApplyOutputMute();
    if (m_Impl)
    {
        m_Impl->clips.reserve(256);
        m_Impl->voices.reserve(config.maxVoices);
        m_Impl->freeVoices.reserve(config.maxVoices);
        m_Impl->audioOrigin = Mathematics::WorldPosition{};
        m_Impl->listeners.assign(ma_engine_get_listener_count(m_Backend->GetEngine()), ListenerState{});
    }

    // Install asset event callback (queue-only; may be called from non-main threads).
    if (m_Assets && m_Impl && m_Impl->assetCallbackHandle == 0)
    {
        m_Impl->assetCallbackHandle = m_Assets->GetEventDispatcher().AddCallback(
            [this](const AssetEvent& e)
            {
                if (!m_Impl)
                    return;
                if (e.Type != AssetType::Audio)
                    return;

                std::lock_guard<std::mutex> lk(m_Impl->assetEventMutex);
                if (e.EventType == AssetEventType::AssetReloaded)
                {
                    m_Impl->pendingAudioReloads.push_back(e.AssetGuid);
                }
                else if (e.EventType == AssetEventType::AssetDestroyed)
                {
                    m_Impl->pendingAudioDestroys.push_back(e.AssetGuid);
                }
            });
    }

    Logger::Log::Info("AudioSystem initialized");
    return true;
}

void AudioSystem::Shutdown()
{
    if (!m_Initialized)
    {
        return;
    }

    if (m_Backend)
    {
        // Stop and free all voices before tearing down engine.
        if (m_Impl)
        {
            for (auto& v : m_Impl->voices)
            {
                if (!v.alive)
                    continue;
                if (v.soundInit)
                {
                    ma_sound_stop(&v.sound);
                    ma_sound_uninit(&v.sound);
                    v.soundInit = false;
                }
                if (v.decoderInit)
                {
                    ma_decoder_uninit(&v.decoder);
                    v.decoderInit = false;
                }
                if (v.bufferRefInit)
                {
                    ma_audio_buffer_ref_uninit(&v.bufferRef);
                    v.bufferRefInit = false;
                }
                v.alive = false;
                v.state = Impl::VoiceState::Empty;
                v.startSeq = 0;
            }
        }

        m_Backend->Shutdown();
        m_Backend.reset();
    }

    if (m_Impl)
    {
        if (m_Assets && m_Impl->assetCallbackHandle != 0)
        {
            m_Assets->GetEventDispatcher().RemoveCallback(m_Impl->assetCallbackHandle);
            m_Impl->assetCallbackHandle = 0;
        }

        m_Impl->guidToClip.Clear();
        m_Impl->clips.clear();
        m_Impl->voices.clear();
        m_Impl->freeVoices.clear();
        m_Impl->listeners.clear();
    }

    m_Initialized = false;
    Logger::Log::Info("AudioSystem shutdown");
}

void AudioSystem::Update(float dt)
{
    if (!m_Initialized || !m_Backend)
    {
        return;
    }
    m_Backend->Update(dt);

    if (!m_Impl)
        return;

    // 0) Pump asset events (thread-safe queue). This is important for hot-reload:
    // we stop affected voices and refresh clip data from the reloaded asset.
    {
        std::vector<GUID> reloads;
        std::vector<GUID> destroys;
        {
            std::lock_guard<std::mutex> lk(m_Impl->assetEventMutex);
            reloads.swap(m_Impl->pendingAudioReloads);
            destroys.swap(m_Impl->pendingAudioDestroys);
        }

        auto dedupe = [](std::vector<GUID>& v)
        {
            if (v.size() <= 1)
                return;
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
        };

        dedupe(reloads);
        dedupe(destroys);

        for (const GUID& g : destroys)
        {
            const AudioClipHandle* known = m_Impl->guidToClip.Find(g);
            if (!known)
                continue;

            const AudioClipHandle clip = *known;
            const std::uint32_t slotIndex = clip.Index();
            if (slotIndex >= m_Impl->clips.size())
                continue;

            const bool stoppedVoices = StopVoicesForClip(clip);

            auto& c = m_Impl->clips[slotIndex];
            c.future.reset();
            c.pcmF32.clear();
            c.encodedBytes.clear();
            c.pcmFormat = ma_format_unknown;
            c.channels = 0;
            c.sampleRate = 0;
            c.frameCount = 0;
            c.unfillableAsset.reset();
            Impl::MarkFailed(c, "Audio asset destroyed");
            if (stoppedVoices)
                m_Impl->WarnVoicesStoppedForFailedClip(clip);
        }

        for (const GUID& g : reloads)
        {
            const AudioClipHandle* known = m_Impl->guidToClip.Find(g);
            if (!known)
                continue;

            const AudioClipHandle clip = *known;
            const std::uint32_t slotIndex = clip.Index();
            if (slotIndex >= m_Impl->clips.size())
                continue;

            const bool stoppedVoices = StopVoicesForClip(clip);

            auto& c = m_Impl->clips[slotIndex];
            c.future.reset();
            c.unfillableAsset.reset();

            SharedPtr<Asset> base = m_Assets ? m_Assets->GetAsset(g) : nullptr;
            auto* a = base ? dynamic_cast<AudioAsset*>(base.get()) : nullptr;
            if (!a || !a->IsLoaded())
            {
                c.pcmF32.clear();
                c.encodedBytes.clear();
                c.pcmFormat = ma_format_unknown;
                c.channels = 0;
                c.sampleRate = 0;
                c.frameCount = 0;
                Impl::MarkFailed(c, "Reloaded audio asset not available/loaded");
                if (stoppedVoices)
                    m_Impl->WarnVoicesStoppedForFailedClip(clip);
                continue;
            }

            // With no voice stopped, the retry poll gives the reload's one warning.
            if (!Impl::FillFromAudioAsset(*a, c) && stoppedVoices)
            {
                c.unfillableAsset = base;
                m_Impl->WarnVoicesStoppedForFailedClip(clip);
            }
        }
    }

    // 1) Promote any loaded clips.
    for (auto& c : m_Impl->clips)
    {
        if (!c.alive)
            continue;

        // Handle async loading clips
        if (c.state == Impl::ClipState::Loading && c.future.has_value())
        {
            // Non-blocking poll.
            if (c.future->wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
                continue;

            SharedPtr<Asset> base = c.future->get();
            c.future.reset();

            SharedPtr<AudioAsset> a;
            if (base)
            {
                a = std::dynamic_pointer_cast<AudioAsset>(base);
                if (!a)
                {
                    // Fallback: try dynamic_cast on raw pointer
                    AudioAsset* rawPtr = dynamic_cast<AudioAsset*>(base.get());
                    if (rawPtr)
                    {
                        a = std::shared_ptr<AudioAsset>(base, rawPtr);
                    }
                    else if (base->GetType() == AssetType::Audio)
                    {
                        // Last resort: if asset type is Audio, use static_cast
                        a = std::static_pointer_cast<AudioAsset>(base);
                        Logger::Log::Debug("Audio: Used static_cast workaround for async load (GUID={})", c.guid.ToString());
                    }
                }
            }
            
            if (!a || !a->IsLoaded())
            {
                Impl::MarkFailed(c, "Asset load failed or asset is not AudioAsset");
                Logger::Log::Warning("Audio: Async load failed for GUID={}, a={}, loaded={}", 
                    c.guid.ToString(), (a != nullptr), (a ? a->IsLoaded() : false));
                continue;
            }

            if (!Impl::FillFromAudioAsset(*a, c))
            {
                c.unfillableAsset = a;
                Logger::Log::Warning("Audio: FillFromAudioAsset failed for async-loaded asset GUID={}, error='{}'",
                    c.guid.ToString(), c.error);
            }
            continue;
        }

        // Retry failed clips if asset is now available and loaded
        if (c.state == Impl::ClipState::Failed && m_Assets)
        {
            SharedPtr<Asset> existing = m_Assets->GetAsset(c.guid);
            if (existing)
            {
                SharedPtr<AudioAsset> a = std::dynamic_pointer_cast<AudioAsset>(existing);
                if (!a)
                {
                    // Fallback: try dynamic_cast on raw pointer (workaround for RTTI issues)
                    AudioAsset* rawPtr = dynamic_cast<AudioAsset*>(existing.get());
                    if (rawPtr)
                    {
                        a = std::shared_ptr<AudioAsset>(existing, rawPtr);
                    }
                    else if (existing->GetType() == AssetType::Audio)
                    {
                        // Last resort: if asset type is Audio, use static_cast
                        a = std::static_pointer_cast<AudioAsset>(existing);
                        Logger::Log::Debug("Audio: Used static_cast workaround for retry (GUID={})", c.guid.ToString());
                    }
                }
                
                if (a && a->IsLoaded() && !Impl::IsUnfillableAsset(c, existing))
                {
                    Logger::Log::Debug("Audio: Retrying failed clip - asset is now loaded (GUID={})", c.guid.ToString());
                    c.error.clear();
                    if (Impl::FillFromAudioAsset(*a, c))
                    {
                        Logger::Log::Info("Audio: Successfully recovered failed clip (GUID={})", c.guid.ToString());
                    }
                    else
                    {
                        c.unfillableAsset = existing;
                        Logger::Log::Warning("Audio: Retry FillFromAudioAsset still failed for GUID={}, error='{}'",
                            c.guid.ToString(), c.error);
                    }
                }
            }
        }
    }

    // 2) Start any pending voices whose clips are ready.
    for (std::uint32_t slot = 0; slot < m_Impl->voices.size(); ++slot)
    {
        auto& v = m_Impl->voices[slot];
        if (!v.alive || v.state != Impl::VoiceState::Pending || v.paused)
            continue;

        const AudioEmitterHandle vh(slot, v.version);

        if (!v.clip.IsValid())
        {
            Stop(vh);
            continue;
        }

        const std::uint32_t clipIdx = v.clip.Index();
        if (clipIdx >= m_Impl->clips.size())
        {
            Stop(vh);
            continue;
        }

        auto& c = m_Impl->clips[clipIdx];
        if (!c.alive || c.version != v.clip.Version())
        {
            Stop(vh);
            continue;
        }

        if (c.state == Impl::ClipState::Failed)
        {
            Logger::Log::Warning("Audio: Cannot play clip - state is Failed, error='{}'", c.error.empty() ? "unknown" : c.error);
            Stop(vh);
            continue;
        }

        if (c.state != Impl::ClipState::ReadyPcm && c.state != Impl::ClipState::ReadyEncoded)
        {
            // Clip is still loading or in an invalid state
            if (c.state == Impl::ClipState::Loading)
            {
                Logger::Log::Debug("Audio: Clip still loading, waiting for asset load to complete (GUID={})", c.guid.ToString());
            }
            else
            {
                Logger::Log::Debug("Audio: Clip not ready for playback (state={})", (int)c.state);
            }
            continue;
        }

        if (c.state == Impl::ClipState::ReadyPcm)
        {
            // Initialize per-voice data source (buffer ref with its own cursor).
            const ma_result br =
                ma_audio_buffer_ref_init(c.pcmFormat, c.channels, c.pcmF32.data(), c.frameCount, &v.bufferRef);
            if (br != MA_SUCCESS)
            {
                Logger::Log::Warning("Audio: ma_audio_buffer_ref_init failed (ma_result={})", (int)br);
                Stop(vh);
                continue;
            }
            v.bufferRef.sampleRate = c.sampleRate;
            v.bufferRefInit = true;
            v.sourceType = Impl::SourceType::PcmBufferRef;
        }
        else
        {
            // Initialize per-voice decoder from in-memory encoded data.
            ma_decoder_config cfg = MakeDecoderConfig();
            const ma_result dr = ma_decoder_init_memory(c.encodedBytes.data(), c.encodedBytes.size(), &cfg, &v.decoder);
            if (dr != MA_SUCCESS)
            {
                Logger::Log::Warning("Audio: ma_decoder_init_memory failed (ma_result={})", (int)dr);
                Stop(vh);
                continue;
            }
            v.decoderInit = true;
            v.sourceType = Impl::SourceType::Decoder;
        }

        ma_sound_group* group = m_Backend->GetBusGroup(v.opts.bus);
        ma_uint32 flags = 0;
        if (!v.opts.spatialized && !v.is3D)
            flags |= MA_SOUND_FLAG_NO_SPATIALIZATION;
        if (v.opts.loop)
            flags |= MA_SOUND_FLAG_LOOPING;

        ma_engine* eng = m_Backend->GetEngine();
        ma_data_source* ds = (v.sourceType == Impl::SourceType::PcmBufferRef)
                                 ? reinterpret_cast<ma_data_source*>(&v.bufferRef)
                                 : reinterpret_cast<ma_data_source*>(&v.decoder);

        ma_sound_config soundConfig = ma_sound_config_init_2(eng);
        soundConfig.pDataSource = ds;
        soundConfig.flags = flags;
        soundConfig.pInitialAttachment = group;
        // A volume change ramps over the time in which the spatializer ramps a distance or pan change
        // (8 ms), so a fade of one SetVolume each frame has no steps. The start volume is not ramped.
        soundConfig.volumeSmoothTimeInPCMFrames = eng->gainSmoothTimeInFrames;
        const ma_result sr = ma_sound_init_ex(eng, &soundConfig, &v.sound);
        if (sr != MA_SUCCESS)
        {
            Logger::Log::Warning("Audio: ma_sound_init_ex failed (ma_result={} '{}')", (int)sr, ma_result_description(sr));
            Stop(vh);
            continue;
        }
        v.soundInit = true;
        MiniaudioBackend::ApplySoundHandedness(v.sound);

        ma_sound_set_volume(&v.sound, v.opts.volume);
        ma_sound_set_pitch(&v.sound, v.opts.pitch);
        if (!Impl::IsSpatialized(v))
            ma_sound_set_pan(&v.sound, v.opts.pan);

        if (v.is3D || v.opts.spatialized)
        {
            m_Impl->HandVoicePosition(v);
            ma_sound_set_velocity(&v.sound, v.velocity.x, v.velocity.y, v.velocity.z);
            ApplyFalloff(v.sound, v.opts.falloff);
        }

        // Verify device is started before attempting to play sound
        ma_device* dev = ma_engine_get_device(eng);
        if (dev != nullptr)
        {
            ma_device_state deviceState = ma_device_get_state(dev);
            if (deviceState != ma_device_state_started)
            {
                Logger::Log::Warning("Audio: Device not started (state={}) when attempting to play sound. Attempting to start...", (int)deviceState);
                const ma_result startResult = ma_device_start(dev);
                if (startResult != MA_SUCCESS)
                {
                    Logger::Log::Error("Audio: Failed to start device for playback (ma_result={} '{}')", (int)startResult, ma_result_description(startResult));
                }
                else
                {
                    Logger::Log::Info("Audio: Device started successfully for playback");
                }
            }
        }

        const ma_result startResult = ma_sound_start(&v.sound);
        if (startResult != MA_SUCCESS)
        {
            Logger::Log::Warning("Audio: ma_sound_start failed (ma_result={} '{}')", (int)startResult, ma_result_description(startResult));
        }
        else
        {
            Logger::Log::Debug("Audio: Sound started successfully (clip={}, volume={:.2f}, loop={})", v.clip.Index(), v.opts.volume, v.opts.loop);
        }
        v.state = Impl::VoiceState::Playing;
        v.startSeq = m_Impl->nextVoiceStartSeq++;
    }

    // 3) Reap finished voices. miniaudio stops a looping voice at its end only when its clip gives
    // no frames to loop (two empty reads in a row); such a voice is reaped with a warning.
    for (std::uint32_t slot = 0; slot < m_Impl->voices.size(); ++slot)
    {
        auto& v = m_Impl->voices[slot];
        if (!v.alive || v.state != Impl::VoiceState::Playing || !v.soundInit || v.paused)
            continue;

        if (ma_sound_at_end(&v.sound))
        {
            if (v.opts.loop)
            {
                Logger::Log::Warning("Audio: a looping voice of clip '{}' ended: the clip gave no frames to loop",
                                     m_Impl->ClipLabel(v.clip));
                if (Impl::ClipSlot* clip = m_Impl->FindClip(v.clip))
                    clip->gaveNoFrames = true;
            }
            ma_sound_stop(&v.sound);
            ma_sound_uninit(&v.sound);
            v.soundInit = false;

            if (v.decoderInit)
            {
                ma_decoder_uninit(&v.decoder);
                v.decoderInit = false;
            }
            if (v.bufferRefInit)
            {
                ma_audio_buffer_ref_uninit(&v.bufferRef);
                v.bufferRefInit = false;
            }

            v.alive = false;
            v.state = Impl::VoiceState::Empty;
            v.startSeq = 0;
            v.sourceType = Impl::SourceType::None;
            v.clip = AudioClipHandle{};
            v.version = NextSlotVersion(v.version);
            m_Impl->freeVoices.push_back(slot);
        }
    }

    // Per-bus VU: bus 0 from device callback; buses 1-5 from per-bus PCM meter nodes in the backend (no override here).
}

AudioClipHandle AudioSystem::ResolveClip(const GUID& guid)
{
    if (!m_Impl)
        return AudioClipHandle{};

    // Fast path: already known.
    if (const AudioClipHandle* known = m_Impl->guidToClip.Find(guid))
        return *known;

    // A new slot: a clip slot keeps its GUID until Shutdown, so clip slots are never reused.
    const std::uint32_t slotIndex = static_cast<std::uint32_t>(m_Impl->clips.size());
    m_Impl->clips.emplace_back();

    auto& slot = m_Impl->clips[slotIndex];
    slot.alive = true;
    slot.guid = guid;
    slot.state = Impl::ClipState::Loading;
    slot.error.clear();
    slot.future.reset();
    slot.pcmFormat = ma_format_unknown;
    slot.channels = 0;
    slot.sampleRate = 0;
    slot.frameCount = 0;
    slot.pcmF32.clear();
    slot.encodedBytes.clear();

    const AudioClipHandle handle(slotIndex, slot.version);
    m_Impl->guidToClip.InsertOrAssign(guid, handle);

    // If already loaded, populate immediately; otherwise kick async load.
    if (!m_Assets)
    {
        Impl::MarkFailed(slot, "No AssetManager");
        return handle;
    }

    SharedPtr<Asset> existing = m_Assets->GetAsset(guid);
    if (existing)
    {
        Logger::Log::Debug("Audio: ResolveClip - Found existing asset for GUID={}, type={}, state={}", 
            guid.ToString(), 
            AssetTypeToString(existing->GetType()),
            AssetStateToString(existing->GetState()));
            
        // Try dynamic_pointer_cast first
        SharedPtr<AudioAsset> a = std::dynamic_pointer_cast<AudioAsset>(existing);
        if (!a)
        {
            // Fallback: try dynamic_cast on raw pointer and wrap if successful
            AudioAsset* rawPtr = dynamic_cast<AudioAsset*>(existing.get());
            if (rawPtr)
            {
                // If dynamic_cast works on raw pointer, the issue is with dynamic_pointer_cast
                // This can happen with some compiler/RTTI configurations
                // Create a new shared_ptr that shares ownership with the original
                a = std::shared_ptr<AudioAsset>(existing, rawPtr);
                Logger::Log::Debug("Audio: ResolveClip - Used raw pointer dynamic_cast workaround for GUID={}", guid.ToString());
            }
            else
            {
                // Last resort: if asset type is Audio, use static_cast
                // This is safe because we've verified the asset type is Audio
                // The dynamic_cast failure is likely due to RTTI issues across translation units
                if (existing->GetType() == AssetType::Audio)
                {
                    // Type matches, safe to use static_cast
                    a = std::static_pointer_cast<AudioAsset>(existing);
                    Logger::Log::Debug("Audio: ResolveClip - Used static_cast workaround for GUID={} (dynamic_cast failed but type is Audio)", guid.ToString());
                }
                else
                {
                    Impl::MarkFailed(slot, "Asset is not an AudioAsset");
                    const auto* existingAsset = existing.get();
                    Logger::Log::Warning("Audio: ResolveClip - Asset with GUID={} is not an AudioAsset (type={}, name={}, actual type={})", 
                        guid.ToString(), 
                        AssetTypeToString(existing->GetType()),
                        existing->GetName(),
                        typeid(*existingAsset).name());
                    return handle;
                }
            }
        }
        
        if (a->IsLoaded())
        {
            Logger::Log::Debug("Audio: ResolveClip - Asset is loaded, filling clip data (GUID={}, format={}, sampleRate={}, channels={})", 
                guid.ToString(),
                (int)a->GetFormat(),
                a->GetSampleRate(),
                (int)a->GetChannels());
                
            if (!Impl::FillFromAudioAsset(*a, slot))
            {
                slot.unfillableAsset = a;
                Logger::Log::Warning("Audio: ResolveClip - FillFromAudioAsset failed for GUID={}, error='{}'",
                    guid.ToString(), slot.error);
            }
            else
            {
                Logger::Log::Debug("Audio: ResolveClip - Successfully populated clip from loaded asset (GUID={}, state={})", 
                    guid.ToString(), (int)slot.state);
            }
            return handle;
        }
        else
        {
            // Asset exists but isn't loaded yet - kick async load and wait for it
            Logger::Log::Debug("Audio: ResolveClip - Asset exists but not loaded yet (state={}), requesting async load (GUID={})", 
                AssetStateToString(existing->GetState()), guid.ToString());
            slot.future.emplace(m_Assets->LoadAssetAsync(guid, AssetLoadPriority::High));
            return handle;
        }
    }

    // Not loaded yet. Request async load.
    slot.future.emplace(m_Assets->LoadAssetAsync(guid, AssetLoadPriority::Normal));
    return handle;
}

AudioClipHandle AudioSystem::ResolveClip(const GameEngine::AudioAsset& asset)
{
    const AudioClipHandle h = ResolveClip(asset.GetGUID());
    if (!m_Impl || !h.IsValid())
        return h;

    const std::uint32_t slotIndex = h.Index();
    if (slotIndex >= m_Impl->clips.size())
        return h;

    auto& slot = m_Impl->clips[slotIndex];
    if (!slot.alive || slot.version != h.Version())
        return h;

    if (asset.IsLoaded())
    {
        slot.future.reset();
        (void)Impl::FillFromAudioAsset(asset, slot);
    }

    return h;
}

AudioClipLoadStatus AudioSystem::GetClipLoadStatus(AudioClipHandle clip) const
{
    const Impl::ClipSlot* slot = m_Impl ? m_Impl->FindClip(clip) : nullptr;
    if (!slot)
        return AudioClipLoadStatus{};
    AudioClipLoadStatus status{};
    status.LoadCount = slot->loadCount;
    const bool filled = slot->state == Impl::ClipState::ReadyPcm || slot->state == Impl::ClipState::ReadyEncoded;
    status.CanPlay = filled && !slot->gaveNoFrames;
    return status;
}

AudioEmitterHandle AudioSystem::Play2D(const GUID& guid, const PlayOptions& opts)
{
    if (!m_Initialized || !m_Backend || !m_Impl)
    {
        Logger::Log::Warning("Audio: Play2D failed - AudioSystem not initialized (initialized={}, backend={}, impl={})", 
            m_Initialized, (m_Backend != nullptr), (m_Impl != nullptr));
        return AudioEmitterHandle{};
    }
    
    Logger::Log::Debug("Audio: Play2D requested for GUID={}", guid.ToString());
    AudioClipHandle clip = ResolveClip(guid);
    if (!clip.IsValid())
    {
        Logger::Log::Warning("Audio: Play2D failed - ResolveClip returned invalid handle for GUID={}", guid.ToString());
        return AudioEmitterHandle{};
    }
    
    return Play2D(clip, opts);
}

AudioEmitterHandle AudioSystem::Play2D(const GameEngine::AudioAsset& asset, const PlayOptions& opts)
{
    return Play2D(asset.GetGUID(), opts);
}

AudioEmitterHandle AudioSystem::Play2D(AudioClipHandle clip, const PlayOptions& opts)
{
    if (!m_Initialized || !m_Backend || !m_Impl)
    {
        Logger::Log::Warning("Audio: Play2D failed - AudioSystem not initialized");
        return AudioEmitterHandle{};
    }
    if (!clip.IsValid())
    {
        Logger::Log::Warning("Audio: Play2D failed - invalid clip handle");
        return AudioEmitterHandle{};
    }
    
    // Check clip state
    const std::uint32_t clipIdx = clip.Index();
    if (clipIdx < m_Impl->clips.size())
    {
        const auto& c = m_Impl->clips[clipIdx];
        if (c.alive && c.version == clip.Version())
        {
            Logger::Log::Debug("Audio: Play2D - clip state={}, error='{}'", 
                (int)c.state, c.error.empty() ? "none" : c.error);
        }
    }

    const std::optional<std::uint32_t> slotIndex = TakeVoiceSlot();
    if (!slotIndex)
    {
        Logger::Log::Warning("Audio: Play2D failed - no voice slot (the voice limit is {})", m_Config.maxVoices);
        return AudioEmitterHandle{};
    }

    auto& v = m_Impl->voices[*slotIndex];
    v.alive = true;
    v.state = Impl::VoiceState::Pending;
    v.paused = false;
    v.startSeq = 0;
    v.clip = clip;
    v.opts = SanitizePlayOptions(opts, opts.spatialized, *slotIndex);
    v.is3D = false;
    v.world = 0;
    v.position = Mathematics::WorldPosition{};
    v.velocity = Mathematics::Vector3{};
    v.sourceType = Impl::SourceType::None;
    v.soundInit = false;
    v.bufferRefInit = false;
    v.decoderInit = false;

    const AudioEmitterHandle handle(*slotIndex, v.version);

    // Start immediately if possible to avoid 1-frame latency for callers like the Inspector.
    Update(0.0f);

    return handle;
}

std::optional<std::uint32_t> AudioSystem::TakeVoiceSlot()
{
    if (m_Impl->freeVoices.empty() && m_Impl->voices.size() < m_Config.maxVoices)
    {
        m_Impl->voices.emplace_back();
        return static_cast<std::uint32_t>(m_Impl->voices.size() - 1);
    }

    if (m_Impl->freeVoices.empty())
    {
        std::optional<std::uint32_t> victim = m_Impl->FindOldestVoice(/*allowLooping*/ false);
        if (!victim)
            victim = m_Impl->FindOldestVoice(/*allowLooping*/ true);
        if (!victim)
            return std::nullopt;
        const Impl::VoiceSlot& stolen = m_Impl->voices[*victim];
        Logger::Log::Warning("Audio: the voice limit ({}) is reached; stopped the oldest {}voice (clip '{}') to start a "
                             "new one. Stop voices that are not heard to keep the others.",
                             m_Config.maxVoices, stolen.opts.loop ? "looping " : "", m_Impl->ClipLabel(stolen.clip));
        Stop(AudioEmitterHandle(*victim, stolen.version));
        if (m_Impl->freeVoices.empty())
            return std::nullopt;
    }

    const std::uint32_t slotIndex = m_Impl->freeVoices.back();
    m_Impl->freeVoices.pop_back();
    return slotIndex;
}

bool AudioSystem::StopVoicesForClip(AudioClipHandle clip)
{
    if (!clip.IsValid())
        return false;
    bool stoppedAny = false;
    for (std::uint32_t slot = 0; slot < m_Impl->voices.size(); ++slot)
    {
        const Impl::VoiceSlot& voice = m_Impl->voices[slot];
        if (!voice.alive || voice.clip != clip)
            continue;
        Stop(AudioEmitterHandle(slot, voice.version));
        stoppedAny = true;
    }
    return stoppedAny;
}

AudioEmitterHandle AudioSystem::Play3D(const GameEngine::AudioAsset& asset,
                                       AudioWorldId world,
                                       const Mathematics::WorldPosition& position,
                                       const Mathematics::Vector3& velocity,
                                       const PlayOptions& opts)
{
    return Play3D(asset.GetGUID(), world, position, velocity, opts);
}

AudioEmitterHandle AudioSystem::Play3D(const GUID& guid,
                                       AudioWorldId world,
                                       const Mathematics::WorldPosition& position,
                                       const Mathematics::Vector3& velocity,
                                       const PlayOptions& opts)
{
    if (!m_Initialized || !m_Backend || !m_Impl)
    {
        Logger::Log::Warning("Audio: Play3D failed - AudioSystem not initialized");
        return AudioEmitterHandle{};
    }
    return Play3D(ResolveClip(guid), world, position, velocity, opts);
}

AudioEmitterHandle AudioSystem::Play3D(AudioClipHandle clip,
                                       AudioWorldId world,
                                       const Mathematics::WorldPosition& position,
                                       const Mathematics::Vector3& velocity,
                                       const PlayOptions& opts)
{
    if (!m_Initialized || !m_Backend || !m_Impl)
    {
        Logger::Log::Warning("Audio: Play3D failed - AudioSystem not initialized");
        return AudioEmitterHandle{};
    }
    if (!clip.IsValid())
    {
        Logger::Log::Warning("Audio: Play3D failed - invalid clip handle");
        return AudioEmitterHandle{};
    }

    const std::optional<std::uint32_t> slotIndex = TakeVoiceSlot();
    if (!slotIndex)
    {
        Logger::Log::Warning("Audio: Play3D failed - no voice slot (the voice limit is {})", m_Config.maxVoices);
        return AudioEmitterHandle{};
    }

    auto& v = m_Impl->voices[*slotIndex];
    v.alive = true;
    v.state = Impl::VoiceState::Pending;
    v.paused = false;
    v.startSeq = 0;
    v.clip = clip;
    v.opts = SanitizePlayOptions(opts, /*spatialized*/ true, *slotIndex);
    v.is3D = true;
    v.world = world;
    v.position = position;
    v.velocity = velocity;
    v.sourceType = Impl::SourceType::None;
    v.soundInit = false;
    v.bufferRefInit = false;
    v.decoderInit = false;

    const AudioEmitterHandle handle(*slotIndex, v.version);

    Update(0.0f);
    return handle;
}

void AudioSystem::SetListener(AudioWorldId /*world*/, std::uint32_t listenerIndex, const ListenerState& state)
{
    if (!m_Initialized || !m_Backend || listenerIndex >= m_Impl->listeners.size())
        return;

    m_Impl->listeners[listenerIndex] = state;
    if (listenerIndex == Impl::kAudioOriginListener && state.Position != m_Impl->audioOrigin)
    {
        MoveAudioOrigin(state.Position);
        return;
    }
    m_Backend->SetListener(listenerIndex, state.Position - m_Impl->audioOrigin, state);
}

void AudioSystem::MoveAudioOrigin(const Mathematics::WorldPosition& origin)
{
    m_Impl->audioOrigin = origin;
    for (std::uint32_t listener = 0; listener < m_Impl->listeners.size(); ++listener)
    {
        const ListenerState& state = m_Impl->listeners[listener];
        m_Backend->SetListener(listener, state.Position - origin, state);
    }
    for (Impl::VoiceSlot& voice : m_Impl->voices)
    {
        if (voice.alive && voice.soundInit && Impl::IsSpatialized(voice))
            m_Impl->HandVoicePosition(voice);
    }
}

void AudioSystem::SetEmitter3D(AudioEmitterHandle emitter,
                               AudioWorldId world,
                               const Mathematics::WorldPosition& position,
                               const Mathematics::Vector3& velocity)
{
    if (!m_Initialized || !m_Impl)
        return;
    if (!emitter.IsValid())
        return;

    const std::uint32_t slotIndex = emitter.Index();
    if (slotIndex >= m_Impl->voices.size())
        return;

    auto& v = m_Impl->voices[slotIndex];
    if (!v.alive || v.version != emitter.Version())
        return;

    v.is3D = true;
    v.world = world;
    v.position = position;
    v.velocity = velocity;

    if (v.soundInit)
    {
        m_Impl->HandVoicePosition(v);
        ma_sound_set_velocity(&v.sound, v.velocity.x, v.velocity.y, v.velocity.z);
    }
}

void AudioSystem::Stop(AudioEmitterHandle emitter)
{
    if (!m_Impl)
        return;
    if (!emitter.IsValid())
        return;

    const std::uint32_t slotIndex = emitter.Index();
    if (slotIndex >= m_Impl->voices.size())
        return;

    auto& v = m_Impl->voices[slotIndex];
    if (!v.alive || v.version != emitter.Version())
        return;

    if (v.soundInit)
    {
        ma_sound_stop(&v.sound);
        ma_sound_uninit(&v.sound);
        v.soundInit = false;
    }
    if (v.decoderInit)
    {
        ma_decoder_uninit(&v.decoder);
        v.decoderInit = false;
    }
    if (v.bufferRefInit)
    {
        ma_audio_buffer_ref_uninit(&v.bufferRef);
        v.bufferRefInit = false;
    }

    v.alive = false;
    v.state = Impl::VoiceState::Empty;
    v.startSeq = 0;
    v.sourceType = Impl::SourceType::None;
    v.clip = AudioClipHandle{};

    v.version = NextSlotVersion(v.version);
    m_Impl->freeVoices.push_back(slotIndex);
}

void AudioSystem::StopAllVoices()
{
    if (!m_Impl)
        return;

    // Walk the slots, not the free list: Stop() raises each slot's version and frees the slot.
    for (std::uint32_t slot = 0; slot < m_Impl->voices.size(); ++slot)
    {
        auto& v = m_Impl->voices[slot];
        if (!v.alive)
            continue;
        AudioEmitterHandle h(slot, v.version);
        Stop(h);
    }
}

bool AudioSystem::IsAlive(AudioEmitterHandle emitter) const
{
    if (!m_Impl)
        return false;
    if (!emitter.IsValid())
        return false;

    const std::uint32_t slotIndex = emitter.Index();
    if (slotIndex >= m_Impl->voices.size())
        return false;

    const auto& v = m_Impl->voices[slotIndex];
    return v.alive && v.version == emitter.Version();
}

bool AudioSystem::IsPlaying(AudioEmitterHandle emitter) const
{
    if (!IsAlive(emitter))
        return false;

    const std::uint32_t slotIndex = emitter.Index();
    const auto& v = m_Impl->voices[slotIndex];
    if (!v.soundInit)
        return false;

    return ma_sound_is_playing(&v.sound) != MA_FALSE;
}

void AudioSystem::SetVolume(AudioEmitterHandle emitter, float linearVolume)
{
    Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v || !IsFiniteVoiceValue(linearVolume, "volume", emitter.Index()))
        return;
    v->opts.volume = ClampVoiceVolume(linearVolume);
    if (v->soundInit)
        ma_sound_set_volume(&v->sound, v->opts.volume);
}

void AudioSystem::SetPitch(AudioEmitterHandle emitter, float pitch)
{
    Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v || !IsUsablePitch(pitch, emitter.Index()))
        return;
    v->opts.pitch = pitch;
    if (v->soundInit)
        ma_sound_set_pitch(&v->sound, pitch);
}

void AudioSystem::SetPan(AudioEmitterHandle emitter, float pan)
{
    Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v || Impl::IsSpatialized(*v) || !IsFiniteVoiceValue(pan, "pan", emitter.Index()))
        return;
    v->opts.pan = ClampVoicePan(pan);
    if (v->soundInit)
        ma_sound_set_pan(&v->sound, v->opts.pan);
}

float AudioSystem::GetVolume(AudioEmitterHandle emitter) const
{
    const Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v)
        return 0.0f;
    return v->soundInit ? ma_sound_get_volume(&v->sound) : v->opts.volume;
}

float AudioSystem::GetPitch(AudioEmitterHandle emitter) const
{
    const Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v)
        return 0.0f;
    return v->soundInit ? ma_sound_get_pitch(&v->sound) : v->opts.pitch;
}

float AudioSystem::GetPan(AudioEmitterHandle emitter) const
{
    const Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v)
        return 0.0f;
    return v->soundInit ? ma_sound_get_pan(&v->sound) : v->opts.pan;
}

std::uint32_t AudioSystem::GetVoiceChannelGains(AudioEmitterHandle emitter, std::span<float> gains) const
{
    const Impl::VoiceSlot* voice = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!voice || !m_Backend)
        return 0;
    if (voice->soundInit)
        return MiniaudioBackend::ReadChannelGains(voice->sound, gains);

    // A pending voice has no sound in the mixer yet.
    const std::uint32_t channels = ma_engine_get_channels(m_Backend->GetEngine());
    const std::span<float> written = gains.first(std::min<std::size_t>(gains.size(), channels));
    std::fill(written.begin(), written.end(), 0.0f);
    return channels;
}

void AudioSystem::Pause(AudioEmitterHandle emitter)
{
    Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v || v->paused)
        return;
    v->paused = true;
    // ma_sound_stop halts the node in place; the data source keeps its cursor.
    if (v->soundInit)
        ma_sound_stop(&v->sound);
}

void AudioSystem::Resume(AudioEmitterHandle emitter)
{
    Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v || !v->paused)
        return;
    v->paused = false;
    if (!v->soundInit)
        return; // pending: starts in Update once its clip is ready
    // ma_sound_start rewinds a sound sitting at its end; a finished one-shot
    // is left for the reaper instead of replaying.
    if (!v->opts.loop && ma_sound_at_end(&v->sound))
        return;
    ma_sound_start(&v->sound);
}

bool AudioSystem::IsPaused(AudioEmitterHandle emitter) const
{
    const Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    return v && v->paused;
}

void AudioSystem::SetFalloff(AudioEmitterHandle emitter, const AudioFalloff& falloff)
{
    Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v || !Impl::IsSpatialized(*v) || !IsUsableMinDistance(falloff.minDistance, emitter.Index()))
        return;
    v->opts.falloff = SanitizeFalloff(falloff);
    if (v->soundInit)
        ApplyFalloff(v->sound, v->opts.falloff);
}

AudioFalloff AudioSystem::GetFalloff(AudioEmitterHandle emitter) const
{
    const Impl::VoiceSlot* v = m_Impl ? m_Impl->FindVoice(emitter) : nullptr;
    if (!v || !Impl::IsSpatialized(*v))
        return {};
    return SanitizeFalloff(v->opts.falloff);
}

std::size_t AudioSystem::GetAliveVoiceCount() const
{
    if (!m_Impl)
        return 0;

    std::size_t count = 0;
    for (const auto& v : m_Impl->voices)
    {
        if (v.alive)
            ++count;
    }
    return count;
}

void AudioSystem::SetBusVolume(AudioBusId bus, float linearVolume)
{
    if (!m_Backend || !m_Initialized)
        return;
    m_Backend->SetBusVolume(bus, linearVolume);
}

float AudioSystem::GetBusVolume(AudioBusId bus) const
{
    if (!m_Backend || !m_Initialized)
        return 1.0f;
    return m_Backend->GetBusVolume(bus);
}

void AudioSystem::ApplyOutputMute()
{
    if (!m_Backend || !m_Initialized)
        return;
    m_Backend->SetOutputMuted(m_MasterMuted || m_ScriptMuted);
}

void AudioSystem::SetMasterMuted(bool muted)
{
    m_MasterMuted = muted;
    ApplyOutputMute();
}

void AudioSystem::SetScriptMuted(bool muted)
{
    m_ScriptMuted = muted;
    ApplyOutputMute();
}

float AudioSystem::GetBusMeterLevel(AudioBusId bus) const
{
    if (!m_Backend || !m_Initialized)
        return 0.0f;
    return m_Backend->GetBusMeterLevel(bus);
}

float AudioSystem::GetOutputLatencyMs() const
{
    if (!m_Backend || !m_Initialized)
        return 0.0f;
    return m_Backend->GetOutputLatencyMs();
}

void AudioSystem::SetOutputCaptureCallback(OutputCaptureCallback callback)
{
    if (!m_Backend || !m_Initialized)
        return;
    m_Backend->SetOutputCaptureCallback(std::move(callback));
}

} // namespace GameEngine::Audio

