// AAC (.aac) and M4A (.m4a) are not registered as audio assets and do not decode.
// Importing or loading one, or an AAC stream under another extension, reports the format
// and supported alternatives.

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AudioAsset.h"
#include "Assets/ParserRegistry.h"
#include "Assets/Parsers/AudioAssetParser.h"
#include "Audio/AudioDecoderConfig.h"
#include "EngineLogCapture.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::AssetManager;
using GameEngine::AssetMetadata;
using GameEngine::AssetRegistry;
using GameEngine::AssetState;
using GameEngine::AssetType;
using GameEngine::AudioAsset;
using GameEngine::AudioAssetParser;
using GameEngine::AudioFormat;
using GameEngine::GUID;
using GameEngine::ParserRegistry;

namespace
{

// Two minimal 11-byte ADTS AAC-LC frames (44.1 kHz, mono, no CRC).
constexpr std::array<GameEngine::uint8, 22> kMinimalAdtsAacBytes = {
    0xFF, 0xF9, 0x50, 0x60, 0x01, 0x60, 0x00, 0x00, 0xD0, 0x40, 0x07,
    0xFF, 0xF9, 0x50, 0x60, 0x01, 0x60, 0x00, 0x00, 0xD0, 0x40, 0x07,
};

// Invalid MPEG-1 Layer III frame (sync 0xFF 0xFB, layer 01, forbidden MP3 bitrate 0xF).
// Every other ADTS field is valid (sample-rate index 12, frame length 11 == buffer size),
// so only the non-zero layer bits distinguish it from ADTS AAC.
constexpr std::array<GameEngine::uint8, 11> kInvalidMp3SingleFrameBytes = {
    0xFF, 0xFB, 0xF0, 0x60, 0x01, 0x60, 0x00, 0x00, 0xD0, 0x40, 0x07,
};

// Two consecutive 11-byte invalid MPEG-1 Layer III frames (sync 0xFF 0xFB, layer 01):
// sample-rate index, frame length, and next-frame 0xFFF sync all match ADTS layout,
// so only the layer check refuses it.
constexpr std::array<GameEngine::uint8, 22> kInvalidMp3TwoFrameBytes = {
    0xFF, 0xFB, 0xF0, 0x60, 0x01, 0x60, 0x00, 0x00, 0xD0, 0x40, 0x07,
    0xFF, 0xFB, 0xF0, 0x60, 0x01, 0x60, 0x00, 0x00, 0xD0, 0x40, 0x07,
};

// First header matches 11-byte ADTS (0xFF 0xF9), while the next frame at offset 11
// carries non-zero MPEG Layer III bits (0xFF 0xFB), isolating the next-frame layer check.
constexpr std::array<GameEngine::uint8, 22> kAdtsFollowedByMp3SyncBytes = {
    0xFF, 0xF9, 0x50, 0x60, 0x01, 0x60, 0x00, 0x00, 0xD0, 0x40, 0x07,
    0xFF, 0xFB, 0xF0, 0x60, 0x01, 0x60, 0x00, 0x00, 0xD0, 0x40, 0x07,
};

// Minimal ISO BMFF header carrying the M4A brand.
constexpr std::array<GameEngine::uint8, 16> kMinimalM4aHeaderBytes = {
    0x00, 0x00, 0x00, 0x10, 'f', 't', 'y', 'p', 'M', '4', 'A', ' ', 0x00, 0x00, 0x00, 0x00,
};

constexpr const char* kExpectedSupportAdvice =
    "which the engine does not decode; re-encode it as Ogg Vorbis, FLAC, MP3 or WAV";

void WriteBytesToFile(const std::filesystem::path& filePath, std::span<const GameEngine::uint8> bytes)
{
    std::ofstream output(filePath, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(output.is_open()) << filePath.string();
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(output.good()) << filePath.string();
}

} // namespace

TEST(AudioAacRefusal, ParserAndRegistryDoNotRegisterAacAsAudio)
{
    const AudioAssetParser parser;
    const std::vector<std::string> extensions = parser.GetSupportedExtensions();
    EXPECT_EQ(std::find(extensions.begin(), extensions.end(), ".aac"), extensions.end());
    EXPECT_EQ(std::find(extensions.begin(), extensions.end(), ".m4a"), extensions.end());
    EXPECT_NE(std::find(extensions.begin(), extensions.end(), ".wav"), extensions.end());
    EXPECT_NE(std::find(extensions.begin(), extensions.end(), ".mp3"), extensions.end());
    EXPECT_NE(std::find(extensions.begin(), extensions.end(), ".ogg"), extensions.end());
    EXPECT_NE(std::find(extensions.begin(), extensions.end(), ".flac"), extensions.end());

    EXPECT_EQ(GameEngine::Audio::FindUnsupportedAudioExtensionFormat(".aac"), "AAC");
    EXPECT_EQ(GameEngine::Audio::FindUnsupportedAudioExtensionFormat(".AAC"), "AAC");
    EXPECT_EQ(GameEngine::Audio::FindUnsupportedAudioExtensionFormat(".m4a"), "M4A");
    EXPECT_EQ(GameEngine::Audio::FindUnsupportedAudioExtensionFormat(".M4A"), "M4A");
    EXPECT_TRUE(GameEngine::Audio::FindUnsupportedAudioExtensionFormat("aac").empty());
    EXPECT_EQ(GameEngine::Audio::FormatUnsupportedAudioMessage("", "Audio/clip.m4a", "M4A"),
              std::string("Audio 'clip' is M4A, ") + kExpectedSupportAdvice);

    ParserRegistry registry;
    ASSERT_TRUE(registry.Initialize());
    EXPECT_FALSE(registry.HasParserForExtension(".aac"));
    EXPECT_FALSE(registry.HasParserForExtension(".m4a"));
    EXPECT_EQ(registry.GetAssetTypeFromExtension(".aac"), AssetType::Unknown);
    EXPECT_EQ(registry.GetAssetTypeFromExtension(".m4a"), AssetType::Unknown);
    registry.Shutdown();
}

TEST(AudioAacRefusal, DirectAudioAssetLoadOfAacNamesFormatAndAlternatives)
{
    const std::filesystem::path tempDir = GameEngine::TestUtils::MakeUniqueTempDirectory("audio_aac_direct");
    std::filesystem::create_directories(tempDir);
    const std::filesystem::path aacPath = tempDir / "theme.aac";
    WriteBytesToFile(aacPath, kMinimalAdtsAacBytes);

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
        AudioAsset asset(GUID::Generate(), aacPath);
        EXPECT_FALSE(asset.Load());
        EXPECT_EQ(asset.GetState(), AssetState::Failed);
        EXPECT_EQ(asset.GetFormat(), AudioFormat::Unknown);
    }

    const std::string expected = std::string("Audio 'theme' is AAC, ") + kExpectedSupportAdvice;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, expected), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "Audio decode init failed"), 0u);

    // An .aac file whose bytes are not raw ADTS (for example, an ID3-tagged or truncated file)
    // still reports the AAC refusal rather than a generic decode error.
    constexpr std::array<GameEngine::uint8, 12> kTaggedBytes = {'I', 'D', '3', 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    std::vector<std::string> taggedLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&taggedLines);
        AudioAsset taggedAsset(GUID::Generate(), "tagged.aac");
        EXPECT_FALSE(taggedAsset.LoadFromData(kTaggedBytes));
        EXPECT_EQ(taggedAsset.GetState(), AssetState::Failed);
        EXPECT_EQ(taggedAsset.GetFormat(), AudioFormat::Unknown);
    }
    const std::string expectedTagged = std::string("Audio 'tagged' is AAC, ") + kExpectedSupportAdvice;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(taggedLines, expectedTagged), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(taggedLines, "Audio decode init failed"), 0u);

    std::error_code removeError;
    std::filesystem::remove_all(tempDir, removeError);
}

TEST(AudioAacRefusal, AdtsAndAdifStreamsUnderAnotherExtensionReportAac)
{
    std::vector<std::string> adtsLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&adtsLines);
        AudioAsset asset(GUID::Generate(), "misnamed-adts.mp3");
        EXPECT_FALSE(asset.LoadFromData(kMinimalAdtsAacBytes));
    }
    const std::string expectedAdts = std::string("Audio 'misnamed-adts' is AAC, ") + kExpectedSupportAdvice;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(adtsLines, expectedAdts), 1u);

    constexpr std::array<GameEngine::uint8, 8> kAdifBytes = {'A', 'D', 'I', 'F', 0x00, 0x00, 0x00, 0x00};
    std::vector<std::string> adifLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&adifLines);
        AudioAsset asset(GUID::Generate(), "misnamed-adif.ogg");
        EXPECT_FALSE(asset.LoadFromData(kAdifBytes));
    }
    const std::string expectedAdif = std::string("Audio 'misnamed-adif' is AAC, ") + kExpectedSupportAdvice;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(adifLines, expectedAdif), 1u);
}

TEST(AudioAacRefusal, InvalidMp3SyncDoesNotReportAac)
{
    const std::array<std::span<const GameEngine::uint8>, 3> cases = {
        std::span<const GameEngine::uint8>(kInvalidMp3SingleFrameBytes),
        std::span<const GameEngine::uint8>(kInvalidMp3TwoFrameBytes),
        std::span<const GameEngine::uint8>(kAdtsFollowedByMp3SyncBytes),
    };

    for (size_t i = 0; i < cases.size(); ++i)
    {
        std::vector<std::string> lines;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
            AudioAsset asset(GUID::Generate(), "corrupt.mp3");
            EXPECT_FALSE(asset.LoadFromData(cases[i])) << "case " << i;
        }
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "is AAC"), 0u) << "case " << i;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "Audio decode init failed"), 1u) << "case " << i;
    }
}

TEST(AudioAacRefusal, ImportedAacIsNotAudioAndReportsPlainRefusalOnScanAndLoad)
{
    const std::filesystem::path tempDir = GameEngine::TestUtils::MakeUniqueTempDirectory("audio_aac_import");
    std::filesystem::create_directories(tempDir);
    const std::filesystem::path aacPath = tempDir / "voiceover.aac";
    WriteBytesToFile(aacPath, kMinimalAdtsAacBytes);

    const std::string expected = std::string("Audio 'voiceover' is AAC, ") + kExpectedSupportAdvice;

    std::vector<std::string> scanLines;
    AssetManager manager;
    AssetMetadata metadata{};
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&scanLines);
        ASSERT_TRUE(manager.Initialize(tempDir));
        manager.WaitForStartupScan();
        ASSERT_TRUE(manager.GetRegistry().TryGetAssetMetadata(aacPath, metadata));
        // Re-submitting the same path through the scan batch path reaches
        // WarnUnsupportedAssetOnce again and must not repeat the warning.
        GameEngine::Vector<AssetMetadata> batch;
        batch.push_back(metadata);
        (void)manager.GetRegistry().RegisterAssetMetadataBatch(std::move(batch), nullptr);
    }

    EXPECT_EQ(metadata.Type, AssetType::Unknown);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(scanLines, expected), 1u);

    std::vector<std::string> loadLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&loadLines);
        const auto loaded = manager.LoadAssetAsync(metadata.Guid, GameEngine::AssetLoadPriority::High).get();
        EXPECT_EQ(loaded, nullptr);
    }

    GameEngine::String suppressedReason;
    ASSERT_TRUE(manager.IsLoadSuppressed(metadata.Guid, &suppressedReason));
    EXPECT_EQ(suppressedReason, expected);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(loadLines, expected), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(loadLines, "Audio decode init failed"), 0u);

    manager.Shutdown();
    std::error_code removeError;
    std::filesystem::remove_all(tempDir, removeError);
}

TEST(AudioAacRefusal, M4aIsRefusedWithPlainFormatMessageOnDirectLoadScanAndAssetLoad)
{
    const std::filesystem::path tempDir = GameEngine::TestUtils::MakeUniqueTempDirectory("audio_m4a_import");
    std::filesystem::create_directories(tempDir);
    const std::filesystem::path m4aPath = tempDir / "podcast.m4a";
    WriteBytesToFile(m4aPath, kMinimalM4aHeaderBytes);

    const std::string expected = std::string("Audio 'podcast' is M4A, ") + kExpectedSupportAdvice;

    std::vector<std::string> directLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&directLines);
        AudioAsset asset(GUID::Generate(), m4aPath);
        EXPECT_FALSE(asset.Load());
        EXPECT_EQ(asset.GetState(), AssetState::Failed);
        EXPECT_EQ(asset.GetFormat(), AudioFormat::Unknown);
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(directLines, expected), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(directLines, "Audio decode init failed"), 0u);

    std::vector<std::string> scanLines;
    AssetManager manager;
    AssetMetadata metadata{};
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&scanLines);
        ASSERT_TRUE(manager.Initialize(tempDir));
        manager.WaitForStartupScan();
        ASSERT_TRUE(manager.GetRegistry().TryGetAssetMetadata(m4aPath, metadata));
        GameEngine::Vector<AssetMetadata> batch;
        batch.push_back(metadata);
        (void)manager.GetRegistry().RegisterAssetMetadataBatch(std::move(batch), nullptr);
    }

    EXPECT_EQ(metadata.Type, AssetType::Unknown);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(scanLines, expected), 1u);

    std::vector<std::string> loadLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&loadLines);
        const auto loaded = manager.LoadAssetAsync(metadata.Guid, GameEngine::AssetLoadPriority::High).get();
        EXPECT_EQ(loaded, nullptr);
    }

    GameEngine::String suppressedReason;
    ASSERT_TRUE(manager.IsLoadSuppressed(metadata.Guid, &suppressedReason));
    EXPECT_EQ(suppressedReason, expected);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(loadLines, expected), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(loadLines, "Audio decode init failed"), 0u);

    manager.Shutdown();
    std::error_code removeError;
    std::filesystem::remove_all(tempDir, removeError);
}
