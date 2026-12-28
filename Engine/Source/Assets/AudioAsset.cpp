#include "Assets/AudioAsset.h"
#include "Assets/AudioAssetTesting.h"
#include "Types/PathUtils.h"

#include "Audio/AudioDecoderConfig.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/FormatNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <string_view>

#include <miniaudio.h>

namespace GameEngine {

namespace {

enum class PcmDecodeStatus : uint8
{
    Succeeded,
    ExceededLimit,
    Failed
};

// Maximum PCM size of one decoded clip, in bytes (64 MiB, about 2.9 minutes of stereo 48 kHz f32
// PCM). Past it, an Auto clip streams and a DecodeToPCM clip fails.
constexpr size_t kMaxDecodedPcmBytes = 64u * 1024u * 1024u;
constexpr ma_uint64 kDecodeChunkFrames = 4096;

// Test override for kMaxDecodedPcmBytes; zero selects the production cap.
std::atomic<size_t> s_MaxDecodedPcmBytesOverride{0};

size_t EffectiveMaxDecodedPcmBytes()
{
    const size_t overrideBytes = s_MaxDecodedPcmBytesOverride.load(std::memory_order_relaxed);
    return (overrideBytes != 0) ? overrideBytes : kMaxDecodedPcmBytes;
}

// Ogg Opus shares the Ogg container and the .ogg extension with Ogg Vorbis, but the
// engine decodes Vorbis only. An Opus stream's first Ogg page carries the "OpusHead"
// identification packet (RFC 7845, section 3): the packet starts after the 27-byte
// page header and its segment table, whose length is the header's last byte.
bool IsOggOpus(std::span<const uint8> data)
{
    constexpr std::string_view kCapturePattern = "OggS";
    constexpr std::string_view kOpusHead = "OpusHead";
    constexpr size_t kPageHeaderBytes = 27;

    if (data.size() < kPageHeaderBytes ||
        std::memcmp(data.data(), kCapturePattern.data(), kCapturePattern.size()) != 0)
    {
        return false;
    }

    const size_t packetStart = kPageHeaderBytes + data[kPageHeaderBytes - 1];
    return data.size() >= packetStart + kOpusHead.size() &&
           std::memcmp(data.data() + packetStart, kOpusHead.data(), kOpusHead.size()) == 0;
}

// ADTS AAC starts with a 12-bit 0xFFF sync word, layer 00, and a valid frame length.
// ADIF AAC starts with the "ADIF" tag.
bool IsAacStreamData(std::span<const uint8> data)
{
    constexpr std::string_view kAdifTag = "ADIF";
    if (data.size() >= kAdifTag.size() &&
        std::memcmp(data.data(), kAdifTag.data(), kAdifTag.size()) == 0)
    {
        return true;
    }

    constexpr size_t kAdtsHeaderWithoutCrcBytes = 7;
    constexpr size_t kAdtsHeaderWithCrcBytes = 9;
    constexpr uint8 kMaxValidSampleRateIndex = 12;

    if (data.size() < kAdtsHeaderWithoutCrcBytes)
        return false;
    if (data[0] != 0xFF || (data[1] & 0xF6) != 0xF0)
        return false;

    const uint8 sampleRateIndex = static_cast<uint8>((data[2] >> 2) & 0x0F);
    if (sampleRateIndex > kMaxValidSampleRateIndex)
        return false;

    const bool protectionAbsent = (data[1] & 0x01) != 0;
    const size_t headerBytes = protectionAbsent ? kAdtsHeaderWithoutCrcBytes : kAdtsHeaderWithCrcBytes;
    const size_t frameLength =
        (static_cast<size_t>(data[3] & 0x03) << 11) |
        (static_cast<size_t>(data[4]) << 3) |
        static_cast<size_t>((data[5] >> 5) & 0x07);
    if (frameLength < headerBytes || frameLength > data.size())
        return false;

    if (frameLength == data.size())
        return true;
    return data.size() >= frameLength + 2 &&
           data[frameLength] == 0xFF &&
           (data[frameLength + 1] & 0xF6) == 0xF0;
}

// Decodes the whole stream in fixed-size chunks. The declared length never sizes the buffer.
PcmDecodeStatus DecodeStreamToPcm(ma_decoder& decoder, ma_uint32 channelCount, ma_uint64 declaredLengthFrames,
                                  size_t maxDecodedPcmBytes, const String& assetName, Vector<float>& outPcmData,
                                  uint64& outFrameCount)
{
    const ma_uint32 effectiveChannels = (channelCount == 0) ? 1u : channelCount;
    const uint64 bytesPerFrame = static_cast<uint64>(effectiveChannels) * sizeof(float);
    const uint64 maxFramesForCap = static_cast<uint64>(maxDecodedPcmBytes) / bytesPerFrame;
    const uint64 reserveFrames = std::min<uint64>(declaredLengthFrames, maxFramesForCap);

    outPcmData.clear();
    outFrameCount = 0;
    if (reserveFrames > 0)
    {
        outPcmData.reserve(static_cast<size_t>(reserveFrames) * static_cast<size_t>(effectiveChannels));
    }

    uint64 totalFrames = 0;
    while (true)
    {
        const uint64 remainingCapFrames = maxFramesForCap - totalFrames;
        const bool atReserveEnd = (reserveFrames > 0 && totalFrames == reserveFrames);

        if (remainingCapFrames == 0 || atReserveEnd)
        {
            Vector<float> probeFrame(effectiveChannels);
            ma_uint64 framesRead = 0;
            const ma_result readResult = ma_decoder_read_pcm_frames(&decoder, probeFrame.data(), 1, &framesRead);
            if (readResult != MA_SUCCESS && readResult != MA_AT_END)
            {
                Logger::Log::Error("Audio decode failed for '{}': ma_result={} '{}', chunk=1, totalFrames={}",
                                   assetName, static_cast<int>(readResult), ma_result_description(readResult),
                                   totalFrames);
                return PcmDecodeStatus::Failed;
            }
            if (framesRead > 1)
            {
                Logger::Log::Error("Audio decode returned {} frames for a 1-frame probe in '{}'",
                                   framesRead, assetName);
                return PcmDecodeStatus::Failed;
            }
            if (framesRead == 0)
            {
                break;
            }
            if (remainingCapFrames == 0)
            {
                return PcmDecodeStatus::ExceededLimit;
            }

            outPcmData.insert(outPcmData.end(), probeFrame.begin(), probeFrame.end());
            totalFrames += framesRead;
            if (readResult == MA_AT_END)
            {
                break;
            }
            continue;
        }

        uint64 chunkFrames = std::min<uint64>(kDecodeChunkFrames, remainingCapFrames);
        if (totalFrames < reserveFrames)
        {
            chunkFrames = std::min<uint64>(chunkFrames, reserveFrames - totalFrames);
        }

        const size_t oldSize = outPcmData.size();
        const size_t chunkSamples = static_cast<size_t>(chunkFrames) * static_cast<size_t>(effectiveChannels);
        outPcmData.resize(oldSize + chunkSamples);

        ma_uint64 framesRead = 0;
        const ma_result readResult =
            ma_decoder_read_pcm_frames(&decoder, outPcmData.data() + oldSize, chunkFrames, &framesRead);
        if (readResult != MA_SUCCESS && readResult != MA_AT_END)
        {
            Logger::Log::Error("Audio decode failed for '{}': ma_result={} '{}', chunk={}, totalFrames={}",
                               assetName, static_cast<int>(readResult), ma_result_description(readResult),
                               chunkFrames, totalFrames);
            return PcmDecodeStatus::Failed;
        }
        if (framesRead > chunkFrames)
        {
            Logger::Log::Error("Audio decode returned {} frames for a {}-frame chunk in '{}'",
                               framesRead, chunkFrames, assetName);
            return PcmDecodeStatus::Failed;
        }

        outPcmData.resize(oldSize + static_cast<size_t>(framesRead) * static_cast<size_t>(effectiveChannels));
        totalFrames += framesRead;

        if (readResult == MA_AT_END || framesRead == 0)
        {
            break;
        }
    }

    if (outPcmData.capacity() > outPcmData.size())
    {
        outPcmData.shrink_to_fit();
    }
    outFrameCount = totalFrames;
    return PcmDecodeStatus::Succeeded;
}

} // namespace

ScopedMaxDecodedPcmBytesForTesting::ScopedMaxDecodedPcmBytesForTesting(size_t maxDecodedPcmBytes)
    : m_PreviousCapBytes(s_MaxDecodedPcmBytesOverride.exchange(maxDecodedPcmBytes, std::memory_order_relaxed))
{
}

ScopedMaxDecodedPcmBytesForTesting::~ScopedMaxDecodedPcmBytesForTesting()
{
    s_MaxDecodedPcmBytesOverride.store(m_PreviousCapBytes, std::memory_order_relaxed);
}

AudioAsset::AudioAsset(const GUID& guid, const std::filesystem::path& path)
    : Asset(guid, AssetType::Audio, path)
    , m_Format(AudioFormat::Unknown)
{
}

AudioAsset::~AudioAsset() {
    Unload();
}

bool AudioAsset::Load() {
    if (GetState() == AssetState::Loaded) {
        return true;
    }

    SetState(AssetState::Loading);
    Logger::Log::Info("Loading audio: {}", PathToNativeUtf8(GetPath()));

    if (!Exists()) {
        Logger::Log::Error("Audio file does not exist: {}", PathToNativeUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }

    // Read file data
    ByteBuffer fileData;
    if (!ReadFileBytesShared(GetPath(), fileData)) {
        Logger::Log::Error("Failed to read audio file: {}", PathToNativeUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }

    const size_t fileSize = fileData.Size();
    return LoadFromDataWithRuntimeSettings(std::move(fileData), RuntimeSettings{}, fileSize);
}

bool AudioAsset::LoadFromData(std::span<const uint8> data) {
    if (GetState() == AssetState::Loaded) {
        return true;
    }

    return LoadFromDataWithRuntimeSettings(ByteBuffer::CopyOf(data), RuntimeSettings{}, data.size());
}

bool AudioAsset::AdoptReloadedPayload(Asset& staged) {
    auto* other = dynamic_cast<AudioAsset*>(&staged);
    if (!other || !other->IsLoaded()) {
        return false;
    }

    // Swap exactly the members Unload() resets plus the decode outputs
    // (format, bit depth, compressed flag). The previous payload moves into
    // `staged`, which frees it when destroyed. Voices that resolved the old
    // PCM pointer keep the same lifetime contract they have under an inline
    // Reload().
    std::swap(m_Format, other->m_Format);
    std::swap(m_SampleRate, other->m_SampleRate);
    std::swap(m_Channels, other->m_Channels);
    std::swap(m_BitDepth, other->m_BitDepth);
    std::swap(m_Duration, other->m_Duration);
    std::swap(m_PcmFormat, other->m_PcmFormat);
    std::swap(m_PcmData, other->m_PcmData);
    std::swap(m_FrameCount, other->m_FrameCount);
    std::swap(m_EncodedData, other->m_EncodedData);
    std::swap(m_IsCompressed, other->m_IsCompressed);
    return true;
}

void AudioAsset::Unload() {
    m_PcmData.clear();
    m_PcmData.shrink_to_fit();
    m_EncodedData = ByteBuffer{};
    m_FrameCount = 0;
    m_Duration = 0.0f;
    m_SampleRate = 0;
    m_Channels = AudioChannels::Mono;
    m_PcmFormat = AudioPCMFormat::Unknown;
    SetState(AssetState::Unloaded);
    
    Logger::Log::Debug("Audio unloaded: {}", GetName());
}

AudioFormat AudioAsset::DetermineFormat(const String& extension) const {
    if (extension == ".wav") return AudioFormat::WAV;
    if (extension == ".mp3") return AudioFormat::MP3;
    if (extension == ".ogg") return AudioFormat::OGG;
    if (extension == ".flac") return AudioFormat::FLAC;
    return AudioFormat::Unknown;
}

bool AudioAsset::ShouldDecodeToPCM(AudioFormat format,
                                  const RuntimeSettings& settings,
                                  size_t fileSizeBytes,
                                  float durationSeconds)
{
    // Explicit policy overrides everything.
    if (settings.loadPolicy == AudioLoadPolicy::DecodeToPCM)
        return true;
    if (settings.loadPolicy == AudioLoadPolicy::Stream)
        return false;

    // A WAV file decodes to PCM unless it passes the decoded size limit.
    if (format == AudioFormat::WAV)
    {
        Logger::Log::Debug("Audio: WAV file detected, forcing DecodeToPCM (size={} bytes)", fileSizeBytes);
        return true;
    }

    // Auto heuristics for compressed formats.
    // File size heuristic.
    if (fileSizeBytes > 0 && fileSizeBytes <= 256u * 1024u)
        return true;

    // Duration heuristics (only if we could determine it).
    if (durationSeconds > 0.0f)
    {
        if (durationSeconds <= 3.0f)
            return true;
        if (durationSeconds > 10.0f)
            return false;
    }

    // Default: decode (better UX for typical SFX).
    return true;
}

bool AudioAsset::LoadFromDataWithRuntimeSettings(ByteBuffer data,
                                                const RuntimeSettings& settings,
                                                size_t fileSizeBytes)
{
    if (GetState() == AssetState::Loaded)
    {
        return true;
    }

    SetState(AssetState::Loading);
    Logger::Log::Info("Loading audio from memory data: {}", GetName());

    if (data.Size() == 0)
    {
        Logger::Log::Error("Empty audio data provided");
        SetState(AssetState::Failed);
        return false;
    }

    const String extension = ToLowerAscii(GetExtension());
    m_Format = DetermineFormat(extension);

    // Probe via miniaudio decoder (cheap header parse; used for duration heuristics + metadata).
    ma_decoder_config decoderConfig = Audio::MakeDecoderConfig();
    ma_decoder decoder{};
    const ma_result initResult = ma_decoder_init_memory(data.Data(), data.Size(), &decoderConfig, &decoder);
    if (initResult != MA_SUCCESS)
    {
        if (IsOggOpus(data))
        {
            Logger::Log::Error("{}", Audio::FormatUnsupportedAudioMessage(GetName(), GetPath(), "Ogg Opus"));
            SetState(AssetState::Failed);
            return false;
        }

        std::string_view unsupportedAudio = Audio::FindUnsupportedAudioExtensionFormat(extension);
        if (unsupportedAudio.empty() && IsAacStreamData(data))
            unsupportedAudio = "AAC";
        if (!unsupportedAudio.empty())
        {
            Logger::Log::Error("{}", Audio::FormatUnsupportedAudioMessage(GetName(), GetPath(), unsupportedAudio));
            SetState(AssetState::Failed);
            return false;
        }

        Logger::Log::Error("Audio decode init failed for '{}': ma_result={} '{}', format={}, size={} bytes",
            GetName(), static_cast<int>(initResult), ma_result_description(initResult),
            extension, data.Size());
        SetState(AssetState::Failed);
        return false;
    }

    ma_format outputFormat = ma_format_unknown;
    ma_uint32 outputChannels = 0;
    ma_uint32 outputSampleRate = 0;
    (void)ma_data_source_get_data_format(reinterpret_cast<ma_data_source*>(&decoder),
                                         &outputFormat, &outputChannels, &outputSampleRate, nullptr, 0);

    ma_uint64 declaredLengthFrames = 0;
    const ma_result lengthResult = ma_data_source_get_length_in_pcm_frames(
        reinterpret_cast<ma_data_source*>(&decoder), &declaredLengthFrames);
    if (lengthResult != MA_SUCCESS)
    {
        declaredLengthFrames = 0;
    }

    float declaredDurationSeconds = 0.0f;
    if (outputSampleRate != 0 && declaredLengthFrames != 0)
    {
        declaredDurationSeconds = static_cast<float>(declaredLengthFrames) / static_cast<float>(outputSampleRate);
    }

    const size_t sizeHint = (fileSizeBytes != 0) ? fileSizeBytes : data.Size();
    const bool decodeToPcm = ShouldDecodeToPCM(m_Format, settings, sizeHint, declaredDurationSeconds);

    // Populate metadata (even for stream).
    m_PcmFormat = AudioPCMFormat::Unknown;
    m_PcmData.clear();
    m_PcmData.shrink_to_fit();
    m_EncodedData = ByteBuffer{};
    m_FrameCount = 0;
    m_SampleRate = outputSampleRate;
    m_Channels = static_cast<AudioChannels>(outputChannels == 0 ? 1 : outputChannels);
    m_BitDepth = 32;
    m_Duration = declaredDurationSeconds;

    // We treat non-WAV as compressed for heuristics/debug.
    m_IsCompressed = (m_Format != AudioFormat::WAV);

    bool decoded = true;
    bool loadedAsPcm = decodeToPcm;

    if (decodeToPcm)
    {
        const size_t maxDecodedPcmBytes = EffectiveMaxDecodedPcmBytes();
        m_PcmFormat = AudioPCMFormat::F32;
        const PcmDecodeStatus decodeStatus =
            DecodeStreamToPcm(decoder, outputChannels, declaredLengthFrames, maxDecodedPcmBytes, GetName(),
                              m_PcmData, m_FrameCount);
        ma_decoder_uninit(&decoder);

        if (decodeStatus == PcmDecodeStatus::Succeeded)
        {
            // Decoded clip duration comes from actual decoded frames, not container metadata.
            m_Duration = (m_SampleRate != 0 && m_FrameCount != 0)
                             ? static_cast<float>(m_FrameCount) / static_cast<float>(m_SampleRate)
                             : 0.0f;
        }
        else if (decodeStatus == PcmDecodeStatus::ExceededLimit &&
                 settings.loadPolicy == AudioLoadPolicy::Auto)
        {
            m_PcmData.clear();
            m_PcmData.shrink_to_fit();
            m_PcmFormat = AudioPCMFormat::Unknown;
            m_FrameCount = 0;
            m_EncodedData = std::move(data);
            loadedAsPcm = false;
            Logger::Log::Warning(
                "Audio '{}' decodes to more than {} of PCM; falling back to Stream",
                GetName(), FormatByteSize(maxDecodedPcmBytes));
        }
        else
        {
            if (decodeStatus == PcmDecodeStatus::ExceededLimit)
            {
                Logger::Log::Error(
                    "Audio '{}' decodes to more than {} of PCM; set its load policy to Stream",
                    GetName(), FormatByteSize(maxDecodedPcmBytes));
            }
            decoded = false;
        }
    }
    else
    {
        ma_decoder_uninit(&decoder);
        // Stream: keep encoded data; no full PCM decode.
        m_EncodedData = std::move(data);
    }

    if (!decoded)
    {
        Unload();
        SetState(AssetState::Failed);
        return false;
    }

    SetState(AssetState::Loaded);
    Logger::Log::Info("Audio loaded: {} (policy={}, {}Hz, {} ch, {:.2f}s)",
                      GetName(),
                      loadedAsPcm ? "DecodeToPCM" : "Stream",
                      m_SampleRate,
                      static_cast<int>(m_Channels),
                      m_Duration);
    return true;
}

} // namespace GameEngine
