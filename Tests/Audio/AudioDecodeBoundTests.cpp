// AudioAsset PCM decode bounds memory by a byte cap, releases spare capacity,
// and derives decoded duration from actual frames.

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AudioAsset.h"
#include "Assets/AudioAssetTesting.h"
#include "Audio/AudioSystem.h"
#include "AudioOutputProbe.h"
#include "AudioTestTone.h"
#include "EngineLogCapture.h"
#include "TestTempDir.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::AssetManager;
using GameEngine::AudioAsset;
using GameEngine::AudioChannels;
using GameEngine::AudioFormat;
using GameEngine::AudioLoadPolicy;
using GameEngine::AudioPCMFormat;
using GameEngine::ByteBuffer;
using GameEngine::GUID;
namespace Audio = GameEngine::Audio;

namespace
{

constexpr std::uint32_t kTestSampleRate = 8000;
constexpr std::uint32_t kChunkFrames = 4096;
constexpr std::uint32_t kPartialTailFrames = 904;
constexpr std::uint32_t kNonPowerOfTwoFrames = kChunkFrames + kPartialTailFrames;
constexpr std::int16_t kQuarterScaleSample = 8192;
constexpr float kQuarterScaleFloat = 0.25f;

void AppendBigEndian16(GameEngine::Vector<GameEngine::uint8>& output, std::uint16_t value)
{
    output.push_back(static_cast<GameEngine::uint8>((value >> 8) & 0xFFu));
    output.push_back(static_cast<GameEngine::uint8>(value & 0xFFu));
}

void AppendBigEndian64(GameEngine::Vector<GameEngine::uint8>& output, std::uint64_t value)
{
    for (int shift = 56; shift >= 0; shift -= 8)
    {
        output.push_back(static_cast<GameEngine::uint8>((value >> shift) & 0xFFu));
    }
}

std::uint8_t ComputeFlacCrc8(const std::uint8_t* bytes, std::size_t length)
{
    constexpr std::uint8_t kFlacCrc8Polynomial = 0x07u;
    std::uint8_t crc = 0;
    for (std::size_t byteIndex = 0; byteIndex < length; ++byteIndex)
    {
        crc ^= bytes[byteIndex];
        for (int bitIndex = 0; bitIndex < 8; ++bitIndex)
        {
            crc = (crc & 0x80u) != 0 ? static_cast<std::uint8_t>((crc << 1) ^ kFlacCrc8Polynomial)
                                     : static_cast<std::uint8_t>(crc << 1);
        }
    }
    return crc;
}

std::uint16_t ComputeFlacCrc16(const std::uint8_t* bytes, std::size_t length)
{
    constexpr std::uint16_t kFlacCrc16Polynomial = 0x8005u;
    std::uint16_t crc = 0;
    for (std::size_t byteIndex = 0; byteIndex < length; ++byteIndex)
    {
        crc ^= static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[byteIndex]) << 8);
        for (int bitIndex = 0; bitIndex < 8; ++bitIndex)
        {
            crc = (crc & 0x8000u) != 0 ? static_cast<std::uint16_t>((crc << 1) ^ kFlacCrc16Polynomial)
                                       : static_cast<std::uint16_t>(crc << 1);
        }
    }
    return crc;
}

void AppendConstantFlacFrame(std::vector<std::uint8_t>& output, std::uint8_t frameNumber, std::uint16_t blockSize,
                             std::int16_t sampleValue)
{
    const std::size_t frameStart = output.size();

    output.push_back(0xFFu);
    output.push_back(0xF8u);
    const std::uint8_t blockSizeCode = (blockSize == kChunkFrames) ? 0x0Cu : 0x07u;
    constexpr std::uint8_t kSampleRate8kHzCode = 0x04u;
    output.push_back(static_cast<std::uint8_t>((blockSizeCode << 4) | kSampleRate8kHzCode));
    constexpr std::uint8_t kMono16BitChannelSampleCode = 0x08u;
    output.push_back(kMono16BitChannelSampleCode);
    output.push_back(frameNumber);
    if (blockSize != kChunkFrames)
    {
        AppendBigEndian16(output, static_cast<std::uint16_t>(blockSize - 1u));
    }

    const std::uint8_t headerCrc = ComputeFlacCrc8(output.data() + frameStart, output.size() - frameStart);
    output.push_back(headerCrc);

    constexpr std::uint8_t kConstantSubframeHeader = 0x00u;
    output.push_back(kConstantSubframeHeader);
    AppendBigEndian16(output, static_cast<std::uint16_t>(sampleValue));

    const std::uint16_t frameCrc = ComputeFlacCrc16(output.data() + frameStart, output.size() - frameStart);
    AppendBigEndian16(output, frameCrc);
}

// Builds a valid mono 16-bit 8 kHz FLAC stream of kNonPowerOfTwoFrames samples
// whose container header declares `declaredFrames`.
ByteBuffer BuildMonoFlac(std::uint64_t declaredFrames)
{
    constexpr std::uint64_t kFlacDeclaredFramesMask = (1ull << 36) - 1ull;
    constexpr std::uint32_t kBitsPerSample = 16;
    constexpr std::uint8_t kStreamInfoLastBlock = 0x80u;
    constexpr std::uint8_t kStreamInfoLengthBytes = 34u;
    constexpr std::size_t kMd5DigestBytes = 16;

    GameEngine::Vector<GameEngine::uint8> bytes;
    AudioTestSupport::AppendTag(bytes, "fLaC");
    bytes.push_back(kStreamInfoLastBlock);
    bytes.push_back(0x00u);
    bytes.push_back(0x00u);
    bytes.push_back(kStreamInfoLengthBytes);

    AppendBigEndian16(bytes, static_cast<std::uint16_t>(kPartialTailFrames));
    AppendBigEndian16(bytes, static_cast<std::uint16_t>(kChunkFrames));
    bytes.insert(bytes.end(), 6, 0x00u);

    const std::uint64_t streamInfoTail =
        (static_cast<std::uint64_t>(kTestSampleRate) << 44) |
        (static_cast<std::uint64_t>(kBitsPerSample - 1u) << 36) |
        (declaredFrames & kFlacDeclaredFramesMask);
    AppendBigEndian64(bytes, streamInfoTail);
    bytes.insert(bytes.end(), kMd5DigestBytes, 0x00u);

    AppendConstantFlacFrame(bytes, 0, static_cast<std::uint16_t>(kChunkFrames), kQuarterScaleSample);
    AppendConstantFlacFrame(bytes, 1, static_cast<std::uint16_t>(kPartialTailFrames), kQuarterScaleSample);
    return ByteBuffer::CopyOf(bytes);
}

// Builds a valid 16-bit 8 kHz RF64 WAV stream of `actualFrames` frames whose
// header declares a 64-bit length of `declaredFrames`.
ByteBuffer BuildRf64Wav(std::uint32_t actualFrames, std::uint64_t declaredFrames, std::uint16_t channelCount)
{
    constexpr std::uint32_t kRf64Sentinel = 0xFFFFFFFFu;
    constexpr std::uint32_t kDs64ChunkBytes = 28u;
    constexpr std::uint16_t kPcmFormatTag = 1;
    constexpr std::uint16_t kBitsPerSample = 16;
    const std::uint16_t bytesPerFrame = static_cast<std::uint16_t>(channelCount * (kBitsPerSample / 8u));
    const std::uint64_t actualDataBytes = static_cast<std::uint64_t>(actualFrames) * bytesPerFrame;
    const std::uint64_t declaredDataBytes =
        (declaredFrames <= std::numeric_limits<std::uint64_t>::max() / bytesPerFrame)
            ? declaredFrames * bytesPerFrame
            : std::numeric_limits<std::uint64_t>::max();

    GameEngine::Vector<GameEngine::uint8> bytes;
    bytes.reserve(80u + static_cast<std::size_t>(actualDataBytes));
    AudioTestSupport::AppendTag(bytes, "RF64");
    AudioTestSupport::AppendLittleEndian32(bytes, kRf64Sentinel);
    AudioTestSupport::AppendTag(bytes, "WAVE");
    AudioTestSupport::AppendTag(bytes, "ds64");
    AudioTestSupport::AppendLittleEndian32(bytes, kDs64ChunkBytes);
    AudioTestSupport::AppendLittleEndian64(bytes, 72ull + actualDataBytes);
    AudioTestSupport::AppendLittleEndian64(bytes, declaredDataBytes);
    AudioTestSupport::AppendLittleEndian64(bytes, declaredFrames);
    AudioTestSupport::AppendLittleEndian32(bytes, 0u);
    AudioTestSupport::AppendTag(bytes, "fmt ");
    AudioTestSupport::AppendLittleEndian32(bytes, 16u);
    AudioTestSupport::AppendLittleEndian16(bytes, kPcmFormatTag);
    AudioTestSupport::AppendLittleEndian16(bytes, channelCount);
    AudioTestSupport::AppendLittleEndian32(bytes, kTestSampleRate);
    AudioTestSupport::AppendLittleEndian32(bytes, kTestSampleRate * bytesPerFrame);
    AudioTestSupport::AppendLittleEndian16(bytes, bytesPerFrame);
    AudioTestSupport::AppendLittleEndian16(bytes, kBitsPerSample);
    AudioTestSupport::AppendTag(bytes, "data");
    AudioTestSupport::AppendLittleEndian32(bytes, kRf64Sentinel);

    for (std::uint32_t frameIndex = 0; frameIndex < actualFrames; ++frameIndex)
    {
        for (std::uint16_t channelIndex = 0; channelIndex < channelCount; ++channelIndex)
        {
            AudioTestSupport::AppendLittleEndian16(bytes, static_cast<std::uint16_t>(kQuarterScaleSample));
        }
    }
    return ByteBuffer::CopyOf(bytes);
}

void ExpectDecodedClipMatchesActualAudio(const AudioAsset& asset, AudioFormat expectedFormat,
                                         AudioChannels expectedChannels, std::uint64_t expectedFrames)
{
    const std::uint64_t channelCount = static_cast<std::uint64_t>(static_cast<int>(expectedChannels));
    const std::uint64_t expectedDataBytes = expectedFrames * channelCount * sizeof(float);
    const float expectedDuration = static_cast<float>(expectedFrames) / static_cast<float>(kTestSampleRate);

    EXPECT_EQ(asset.GetFormat(), expectedFormat);
    EXPECT_EQ(asset.GetChannels(), expectedChannels);
    EXPECT_EQ(asset.GetSampleRate(), kTestSampleRate);
    EXPECT_EQ(asset.GetPCMFormat(), AudioPCMFormat::F32);
    EXPECT_EQ(asset.GetPCMFrameCount(), expectedFrames);
    EXPECT_EQ(asset.GetDataSize(), expectedDataBytes);
    EXPECT_EQ(asset.GetMemoryUsage(), expectedDataBytes);
    EXPECT_NEAR(asset.GetDuration(), expectedDuration, 0.001f);
    ASSERT_NE(asset.GetPCMFloatData(), nullptr);
    EXPECT_NEAR(asset.GetPCMFloatData()[0], kQuarterScaleFloat, 0.001f);
    EXPECT_NEAR(asset.GetPCMFloatData()[expectedFrames * channelCount - 1u], kQuarterScaleFloat, 0.001f);
}

} // namespace

TEST(AudioDecodeBound, FlacWithInflatedDeclaredLengthDecodesWithinActualBound)
{
    constexpr std::uint64_t kModerateInflatedFrames = 8ull * 1000ull * 1000ull;

    for (const AudioLoadPolicy policy : {AudioLoadPolicy::Auto, AudioLoadPolicy::DecodeToPCM})
    {
        SCOPED_TRACE(static_cast<int>(policy));
        AudioAsset asset(GUID::Generate(), "moderate-inflated-length.flac");
        AudioAsset::RuntimeSettings settings{};
        settings.loadPolicy = policy;

        ByteBuffer encoded = BuildMonoFlac(kModerateInflatedFrames);
        const std::size_t encodedSize = encoded.Size();
        ASSERT_TRUE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));
        ExpectDecodedClipMatchesActualAudio(asset, AudioFormat::FLAC, AudioChannels::Mono, kNonPowerOfTwoFrames);
    }
}

TEST(AudioDecodeBound, FlacWithHugeDeclaredLengthDecodesWithinActualBound)
{
    constexpr std::uint64_t kMaxFlacDeclaredFrames = (1ull << 36) - 1ull;

    for (const AudioLoadPolicy policy : {AudioLoadPolicy::Auto, AudioLoadPolicy::DecodeToPCM})
    {
        SCOPED_TRACE(static_cast<int>(policy));
        AudioAsset asset(GUID::Generate(), "inflated-length.flac");
        AudioAsset::RuntimeSettings settings{};
        settings.loadPolicy = policy;

        ByteBuffer encoded = BuildMonoFlac(kMaxFlacDeclaredFrames);
        const std::size_t encodedSize = encoded.Size();
        ASSERT_TRUE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));
        ExpectDecodedClipMatchesActualAudio(asset, AudioFormat::FLAC, AudioChannels::Mono, kNonPowerOfTwoFrames);
    }
}

TEST(AudioDecodeBound, FlacLoadedFromDiskWithHugeDeclaredLengthDecodesWithinActualBound)
{
    constexpr std::uint64_t kMaxFlacDeclaredFrames = (1ull << 36) - 1ull;
    const std::filesystem::path tempDir = GameEngine::TestUtils::MakeUniqueTempDirectory("audio_decode_bound");
    std::filesystem::create_directories(tempDir);
    const std::filesystem::path clipPath = tempDir / "inflated-length.flac";

    {
        const ByteBuffer encoded = BuildMonoFlac(kMaxFlacDeclaredFrames);
        std::ofstream file(clipPath, std::ios::binary);
        ASSERT_TRUE(file.is_open());
        file.write(reinterpret_cast<const char*>(encoded.Data()), static_cast<std::streamsize>(encoded.Size()));
        ASSERT_TRUE(file.good());
    }

    AudioAsset asset(GUID::Generate(), clipPath);
    ASSERT_TRUE(asset.Load());
    ExpectDecodedClipMatchesActualAudio(asset, AudioFormat::FLAC, AudioChannels::Mono, kNonPowerOfTwoFrames);

    std::error_code removeError;
    std::filesystem::remove_all(tempDir, removeError);
}

TEST(AudioDecodeBound, FlacWithUnknownOrShortDeclaredLengthDecodesAllFrames)
{
    for (const std::uint64_t declaredFrames : {0ull, 100ull})
    {
        SCOPED_TRACE(declaredFrames);
        AudioAsset asset(GUID::Generate(), "short-or-unknown.flac");
        AudioAsset::RuntimeSettings settings{};
        settings.loadPolicy = AudioLoadPolicy::Auto;

        ByteBuffer encoded = BuildMonoFlac(declaredFrames);
        const std::size_t encodedSize = encoded.Size();
        ASSERT_TRUE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));
        ExpectDecodedClipMatchesActualAudio(asset, AudioFormat::FLAC, AudioChannels::Mono, kNonPowerOfTwoFrames);
    }
}

TEST(AudioDecodeBound, WavWithInflatedDeclaredLengthDecodesWithinActualBound)
{
    constexpr std::uint64_t kModerateInflatedFrames = 8ull * 1000ull * 1000ull;

    for (const AudioLoadPolicy policy : {AudioLoadPolicy::Auto, AudioLoadPolicy::DecodeToPCM})
    {
        SCOPED_TRACE(static_cast<int>(policy));
        AudioAsset asset(GUID::Generate(), "inflated-length.wav");
        AudioAsset::RuntimeSettings settings{};
        settings.loadPolicy = policy;

        ByteBuffer encoded = BuildRf64Wav(kNonPowerOfTwoFrames, kModerateInflatedFrames, 1u);
        const std::size_t encodedSize = encoded.Size();
        ASSERT_TRUE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));
        ExpectDecodedClipMatchesActualAudio(asset, AudioFormat::WAV, AudioChannels::Mono, kNonPowerOfTwoFrames);
    }
}

TEST(AudioDecodeBound, Rf64WavWithHugeDeclaredLengthDecodesWithinActualBound)
{
    constexpr std::uint64_t kHugeDeclaredFrames = 1ull << 36;
    constexpr std::uint64_t kOverflowRangeStereoFrames = (1ull << 63) + 1ull;

    for (const AudioLoadPolicy policy : {AudioLoadPolicy::Auto, AudioLoadPolicy::DecodeToPCM})
    {
        SCOPED_TRACE(static_cast<int>(policy));

        AudioAsset monoAsset(GUID::Generate(), "huge-declared-mono.wav");
        AudioAsset::RuntimeSettings settings{};
        settings.loadPolicy = policy;
        ByteBuffer monoEncoded = BuildRf64Wav(kNonPowerOfTwoFrames, kHugeDeclaredFrames, 1u);
        const std::size_t monoSize = monoEncoded.Size();
        ASSERT_TRUE(monoAsset.LoadFromDataWithRuntimeSettings(std::move(monoEncoded), settings, monoSize));
        ExpectDecodedClipMatchesActualAudio(monoAsset, AudioFormat::WAV, AudioChannels::Mono, kNonPowerOfTwoFrames);

        AudioAsset stereoAsset(GUID::Generate(), "huge-declared-stereo.wav");
        ByteBuffer stereoEncoded = BuildRf64Wav(kNonPowerOfTwoFrames, kOverflowRangeStereoFrames, 2u);
        const std::size_t stereoSize = stereoEncoded.Size();
        ASSERT_TRUE(stereoAsset.LoadFromDataWithRuntimeSettings(std::move(stereoEncoded), settings, stereoSize));
        ExpectDecodedClipMatchesActualAudio(stereoAsset, AudioFormat::WAV, AudioChannels::Stereo, kNonPowerOfTwoFrames);
    }
}

TEST(AudioDecodeBound, ExactChunkBoundaryClipDecodesCleanly)
{
    for (const std::uint32_t frameCount : {kChunkFrames, kChunkFrames * 2u})
    {
        SCOPED_TRACE(frameCount);
        AudioAsset asset(GUID::Generate(), "exact-chunk.wav");
        ByteBuffer encoded = ByteBuffer::CopyOf(AudioTestSupport::MakeTestToneWav(frameCount, 1u, kQuarterScaleSample));
        const std::size_t encodedSize = encoded.Size();
        AudioAsset::RuntimeSettings settings{};
        settings.loadPolicy = AudioLoadPolicy::DecodeToPCM;

        ASSERT_TRUE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));
        ExpectDecodedClipMatchesActualAudio(asset, AudioFormat::WAV, AudioChannels::Mono, frameCount);
    }
}

TEST(AudioDecodeBound, StreamPolicyKeepsEncodedBytesWithoutPcmAllocation)
{
    constexpr std::uint64_t kMaxFlacDeclaredFrames = (1ull << 36) - 1ull;

    AudioAsset asset(GUID::Generate(), "inflated-stream.flac");
    AudioAsset::RuntimeSettings settings{};
    settings.loadPolicy = AudioLoadPolicy::Stream;

    ByteBuffer encoded = BuildMonoFlac(kMaxFlacDeclaredFrames);
    const std::size_t encodedSize = encoded.Size();
    ASSERT_TRUE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));
    EXPECT_TRUE(asset.HasEncodedData());
    EXPECT_EQ(asset.GetEncodedDataSize(), encodedSize);
    EXPECT_EQ(asset.GetPCMFormat(), AudioPCMFormat::Unknown);
    EXPECT_EQ(asset.GetPCMFrameCount(), 0u);
    EXPECT_EQ(asset.GetDataSize(), 0u);
    EXPECT_EQ(asset.GetMemoryUsage(), encodedSize);
}

TEST(AudioDecodeBound, UnloadReleasesPcmBufferMemory)
{
    AudioAsset asset(GUID::Generate(), "unload-capacity.wav");
    const auto encoded = AudioTestSupport::MakeTestToneWav(kNonPowerOfTwoFrames, 1u, kQuarterScaleSample);
    ASSERT_TRUE(asset.LoadFromData(encoded));
    ASSERT_GT(asset.GetMemoryUsage(), 0u);

    asset.Unload();
    EXPECT_EQ(asset.GetPCMFrameCount(), 0u);
    EXPECT_EQ(asset.GetDataSize(), 0u);
    EXPECT_EQ(asset.GetMemoryUsage(), 0u);
}

TEST(AudioDecodeBound, AutoFallsBackToStreamWhenDecodedPcmExceedsCap)
{
    constexpr std::size_t kLoweredPcmCapBytes = 18u * 1024u;
    const GameEngine::ScopedMaxDecodedPcmBytesForTesting capScope(kLoweredPcmCapBytes);

    for (const std::uint64_t declaredFrames : {std::uint64_t{0}, static_cast<std::uint64_t>(kNonPowerOfTwoFrames)})
    {
        SCOPED_TRACE(declaredFrames);
        AudioAsset asset(GUID::Generate(), "over-cap-auto.flac");
        AudioAsset::RuntimeSettings settings{};
        settings.loadPolicy = AudioLoadPolicy::Auto;

        ByteBuffer encoded = BuildMonoFlac(declaredFrames);
        const GameEngine::uint8* const handedBuffer = encoded.Data();
        const std::size_t encodedSize = encoded.Size();
        ASSERT_TRUE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));

        EXPECT_TRUE(asset.IsLoaded());
        EXPECT_TRUE(asset.HasEncodedData());
        EXPECT_EQ(asset.GetEncodedData(), handedBuffer);
        EXPECT_EQ(asset.GetEncodedDataSize(), encodedSize);
        EXPECT_EQ(asset.GetPCMFormat(), AudioPCMFormat::Unknown);
        EXPECT_EQ(asset.GetPCMFloatData(), nullptr);
        EXPECT_EQ(asset.GetPCMFrameCount(), 0u);
        EXPECT_EQ(asset.GetDataSize(), 0u);
        EXPECT_EQ(asset.GetMemoryUsage(), encodedSize);
        EXPECT_EQ(asset.GetSampleRate(), kTestSampleRate);
        EXPECT_EQ(asset.GetChannels(), AudioChannels::Mono);
        const float expectedDuration = static_cast<float>(declaredFrames) / static_cast<float>(kTestSampleRate);
        EXPECT_NEAR(asset.GetDuration(), expectedDuration, 0.001f);
    }
}

TEST(AudioDecodeBound, AutoWavExceedingCapStreamsAndPlaysFirstFrames)
{
    constexpr std::size_t kLoweredPcmCapBytes = 18u * 1024u;
    constexpr std::uint64_t kSettleBlocks = 4;
    constexpr std::uint64_t kMeasureBlocks = 8;
    constexpr auto kBlockWaitTimeout = std::chrono::seconds(3);
    constexpr float kFrameDeltaSeconds = 0.016f;
    const GameEngine::ScopedMaxDecodedPcmBytesForTesting capScope(kLoweredPcmCapBytes);

    AudioAsset asset(GUID::Generate(), "over-cap-auto.wav");
    AudioAsset::RuntimeSettings settings{};
    settings.loadPolicy = AudioLoadPolicy::Auto;

    ByteBuffer encoded =
        ByteBuffer::CopyOf(AudioTestSupport::MakeTestToneWav(kNonPowerOfTwoFrames, 1u, kQuarterScaleSample));
    const GameEngine::uint8* const handedBuffer = encoded.Data();
    const std::size_t encodedSize = encoded.Size();
    ASSERT_TRUE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));

    EXPECT_TRUE(asset.IsLoaded());
    EXPECT_EQ(asset.GetFormat(), AudioFormat::WAV);
    EXPECT_TRUE(asset.HasEncodedData());
    EXPECT_EQ(asset.GetEncodedData(), handedBuffer);
    EXPECT_EQ(asset.GetEncodedDataSize(), encodedSize);
    EXPECT_EQ(asset.GetPCMFormat(), AudioPCMFormat::Unknown);
    EXPECT_EQ(asset.GetPCMFloatData(), nullptr);
    EXPECT_EQ(asset.GetPCMFrameCount(), 0u);
    EXPECT_EQ(asset.GetDataSize(), 0u);
    EXPECT_EQ(asset.GetMemoryUsage(), encodedSize);
    EXPECT_EQ(asset.GetSampleRate(), kTestSampleRate);
    EXPECT_EQ(asset.GetChannels(), AudioChannels::Mono);
    const float expectedDuration = static_cast<float>(kNonPowerOfTwoFrames) / static_cast<float>(kTestSampleRate);
    EXPECT_NEAR(asset.GetDuration(), expectedDuration, 0.001f);

    // Destruction order: audio stops the null backend thread before assets and probe destroy.
    AudioTestSupport::OutputProbe probe;
    AssetManager assets;
    Audio::AudioSystem audio(assets);
    Audio::AudioSystemConfig config{};
    config.maxVoices = 4;
    config.output = Audio::AudioOutput::Silent;
    ASSERT_TRUE(audio.Initialize(config));
    audio.SetOutputCaptureCallback(
        [outputProbe = &probe](const float* samples, std::uint32_t frameCount, std::uint32_t channels, std::uint32_t)
        { outputProbe->OnBlock(samples, frameCount, channels); });

    const Audio::AudioClipHandle handle = audio.ResolveClip(asset);
    ASSERT_TRUE(handle.IsValid());

    Audio::PlayOptions options{};
    options.volume = 1.0f;
    options.loop = true;
    const Audio::AudioEmitterHandle voice = audio.Play2D(handle, options);
    ASSERT_TRUE(voice.IsValid());

    audio.Update(kFrameDeltaSeconds);
    EXPECT_TRUE(audio.IsAlive(voice));
    EXPECT_TRUE(audio.IsPlaying(voice));

    ASSERT_TRUE(probe.WaitForBlocks(kSettleBlocks, kBlockWaitTimeout));
    probe.ResetPeaks();
    ASSERT_TRUE(probe.WaitForBlocks(kMeasureBlocks, kBlockWaitTimeout));
    EXPECT_NEAR(probe.MaxPeak.load(std::memory_order_relaxed), kQuarterScaleFloat, 0.01f);

    audio.Stop(voice);
    audio.SetOutputCaptureCallback(nullptr);
    audio.Shutdown();
}

TEST(AudioDecodeBound, DecodeToPcmFailsWithFixWhenDecodedPcmExceedsCap)
{
    constexpr std::size_t kLoweredPcmCapBytes = 18u * 1024u;
    const GameEngine::ScopedMaxDecodedPcmBytesForTesting capScope(kLoweredPcmCapBytes);

    std::vector<std::string> logLines;
    AudioAsset asset(GUID::Generate(), "over-cap-pcm.flac");
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&logLines);
        AudioAsset::RuntimeSettings settings{};
        settings.loadPolicy = AudioLoadPolicy::DecodeToPCM;

        ByteBuffer encoded = BuildMonoFlac(0ull);
        const std::size_t encodedSize = encoded.Size();
        EXPECT_FALSE(asset.LoadFromDataWithRuntimeSettings(std::move(encoded), settings, encodedSize));
    }

    EXPECT_FALSE(asset.IsLoaded());
    EXPECT_EQ(asset.GetState(), GameEngine::AssetState::Failed);
    EXPECT_FALSE(asset.HasEncodedData());
    EXPECT_EQ(asset.GetPCMFormat(), AudioPCMFormat::Unknown);
    EXPECT_EQ(asset.GetPCMFloatData(), nullptr);
    EXPECT_EQ(asset.GetPCMFrameCount(), 0u);
    EXPECT_EQ(asset.GetDataSize(), 0u);
    EXPECT_EQ(asset.GetMemoryUsage(), 0u);

    const std::string errorLine = GameEngine::TestLog::FirstLineContaining(logLines, "'over-cap-pcm'");
    EXPECT_FALSE(errorLine.empty()) << "expected an error naming the clip";
    EXPECT_NE(errorLine.find("18 KB"), std::string::npos) << errorLine;
    EXPECT_NE(errorLine.find("Stream"), std::string::npos) << errorLine;
}
