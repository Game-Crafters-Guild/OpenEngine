// DDS (.dds) is not registered as a texture asset and does not decode.
// Importing or loading one, or DDS magic bytes under another extension, reports DDS
// and the supported conversion formats.

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetDependencyExtractor.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ParserRegistry.h"
#include "Assets/Parsers/OtherTextureParser.h"
#include "Assets/TextureAsset.h"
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

using GameEngine::AssetDependencyExtractor;
using GameEngine::AssetManager;
using GameEngine::AssetMetadata;
using GameEngine::AssetState;
using GameEngine::AssetType;
using GameEngine::GUID;
using GameEngine::OtherTextureParser;
using GameEngine::ParserRegistry;
using GameEngine::TextureAsset;
using GameEngine::TextureFormat;

namespace
{

// Minimal 128-byte DDS header: 4-byte "DDS " magic plus 124-byte DDS_HEADER (dwSize = 124).
std::array<GameEngine::uint8, 128> MakeMinimalDdsHeaderBytes()
{
    std::array<GameEngine::uint8, 128> bytes{};
    bytes[0] = 0x44; // 'D'
    bytes[1] = 0x44; // 'D'
    bytes[2] = 0x53; // 'S'
    bytes[3] = 0x20; // ' '
    bytes[4] = 0x7C; // dwSize = 124 (little-endian)
    return bytes;
}

constexpr const char* kExpectedSupportAdvice =
    "which the engine does not decode; convert it to .png, .jpg, .tga, .bmp, .hdr, or .ktx2";

void WriteBytesToFile(const std::filesystem::path& filePath, std::span<const GameEngine::uint8> bytes)
{
    std::ofstream output(filePath, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(output.is_open()) << filePath.string();
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(output.good()) << filePath.string();
}

} // namespace

TEST(TextureDdsRefusal, ParserAndRegistryDoNotRegisterDdsAsTexture)
{
    const OtherTextureParser parser;
    const std::vector<std::string> extensions = parser.GetSupportedExtensions();
    EXPECT_EQ(std::find(extensions.begin(), extensions.end(), ".dds"), extensions.end());
    for (const char* ext : {".bmp", ".tga", ".hdr", ".exr", ".ktx", ".svg"})
        EXPECT_NE(std::find(extensions.begin(), extensions.end(), ext), extensions.end()) << ext;

    EXPECT_EQ(GameEngine::FindUnsupportedTextureExtensionFormat(".dds"), "DDS");
    EXPECT_EQ(GameEngine::FindUnsupportedTextureExtensionFormat(".DDS"), "DDS");
    EXPECT_TRUE(GameEngine::FindUnsupportedTextureExtensionFormat("dds").empty());
    EXPECT_TRUE(GameEngine::FindUnsupportedTextureExtensionFormat(".png").empty());
    EXPECT_EQ(GameEngine::FormatUnsupportedTextureMessage("", "Textures/albedo.dds", "DDS"),
              std::string("Texture 'albedo' is DDS, ") + kExpectedSupportAdvice);
    EXPECT_EQ(GameEngine::FormatUnsupportedTextureMessage("custom", "Textures/albedo.dds", "DDS"),
              std::string("Texture 'custom' is DDS, ") + kExpectedSupportAdvice);

    ParserRegistry registry;
    ASSERT_TRUE(registry.Initialize());
    EXPECT_FALSE(registry.HasParserForExtension(".dds"));
    EXPECT_FALSE(registry.HasParserForExtension(".DDS"));
    EXPECT_EQ(registry.GetAssetTypeFromExtension(".dds"), AssetType::Unknown);
    EXPECT_EQ(registry.GetAssetTypeFromExtension(".DDS"), AssetType::Unknown);

    for (const char* ext : {".png", ".jpg", ".jpeg", ".bmp", ".tga", ".hdr", ".exr", ".ktx", ".ktx2", ".svg"})
    {
        EXPECT_TRUE(registry.HasParserForExtension(ext)) << ext;
        EXPECT_EQ(registry.GetAssetTypeFromExtension(ext), AssetType::Texture) << ext;
    }
    registry.Shutdown();
}

TEST(TextureDdsRefusal, DirectTextureAssetLoadOfDdsNamesFormatAndAlternatives)
{
    const std::filesystem::path tempDir = GameEngine::TestUtils::MakeUniqueTempDirectory("texture_dds_direct");
    std::filesystem::create_directories(tempDir);
    const auto ddsBytes = MakeMinimalDdsHeaderBytes();

    const std::filesystem::path ddsPath = tempDir / "albedo.dds";
    WriteBytesToFile(ddsPath, ddsBytes);
    std::vector<std::string> directLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&directLines);
        TextureAsset asset(GUID::Generate(), ddsPath);
        EXPECT_FALSE(asset.Load());
        EXPECT_EQ(asset.GetState(), AssetState::Failed);
        EXPECT_EQ(asset.GetFormat(), TextureFormat::Unknown);
    }
    const std::string expectedAlbedo = std::string("Texture 'albedo' is DDS, ") + kExpectedSupportAdvice;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(directLines, expectedAlbedo), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(directLines, "not yet implemented"), 0u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(directLines, "could not be decoded"), 0u);

    const std::filesystem::path upperPath = tempDir / "UPPER.DDS";
    WriteBytesToFile(upperPath, ddsBytes);
    std::vector<std::string> upperLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&upperLines);
        TextureAsset asset(GUID::Generate(), upperPath);
        EXPECT_FALSE(asset.Load());
        EXPECT_EQ(asset.GetState(), AssetState::Failed);
        EXPECT_EQ(asset.GetFormat(), TextureFormat::Unknown);
    }
    const std::string expectedUpper = std::string("Texture 'UPPER' is DDS, ") + kExpectedSupportAdvice;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(upperLines, expectedUpper), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(upperLines, "not yet implemented"), 0u);

    std::vector<std::string> memoryLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&memoryLines);
        TextureAsset asset(GUID::Generate(), "memory.dds");
        EXPECT_FALSE(asset.LoadFromData(ddsBytes));
        EXPECT_EQ(asset.GetState(), AssetState::Failed);
        EXPECT_EQ(asset.GetFormat(), TextureFormat::Unknown);
    }
    const std::string expectedMemory = std::string("Texture 'memory' is DDS, ") + kExpectedSupportAdvice;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(memoryLines, expectedMemory), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(memoryLines, "not yet implemented"), 0u);

    // A .dds file without a valid DDS magic still reports the DDS refusal.
    constexpr std::array<GameEngine::uint8, 8> kTruncatedBytes = {'X', 'Y', 'Z', 0x00, 0x01, 0x02, 0x03, 0x04};
    std::vector<std::string> truncatedLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&truncatedLines);
        TextureAsset asset(GUID::Generate(), "truncated.dds");
        EXPECT_FALSE(asset.LoadFromData(kTruncatedBytes));
        EXPECT_EQ(asset.GetState(), AssetState::Failed);
        EXPECT_EQ(asset.GetFormat(), TextureFormat::Unknown);
    }
    const std::string expectedTruncated = std::string("Texture 'truncated' is DDS, ") + kExpectedSupportAdvice;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(truncatedLines, expectedTruncated), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(truncatedLines, "not yet implemented"), 0u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(truncatedLines, "could not be decoded"), 0u);

    const std::filesystem::path truncatedPath = tempDir / "truncated.dds";
    WriteBytesToFile(truncatedPath, kTruncatedBytes);
    std::vector<std::string> truncatedDiskLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&truncatedDiskLines);
        TextureAsset asset(GUID::Generate(), truncatedPath);
        EXPECT_FALSE(asset.Load());
        EXPECT_EQ(asset.GetState(), AssetState::Failed);
        EXPECT_EQ(asset.GetFormat(), TextureFormat::Unknown);
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(truncatedDiskLines, expectedTruncated), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(truncatedDiskLines, "not yet implemented"), 0u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(truncatedDiskLines, "could not be decoded"), 0u);

    std::error_code removeError;
    std::filesystem::remove_all(tempDir, removeError);
}

TEST(TextureDdsRefusal, DdsMagicBytesUnderOtherExtensionsReportDds)
{
    const auto ddsBytes = MakeMinimalDdsHeaderBytes();
    const std::string expected = std::string("Texture 'misnamed' is DDS, ") + kExpectedSupportAdvice;

    const std::vector<const char*> memoryNames = {
        "misnamed.png",
        "misnamed.hdr",
        "misnamed.svg",
        "misnamed",
#if defined(GE_HAVE_KTX)
        "misnamed.ktx2",
#endif
    };
    for (const char* name : memoryNames)
    {
        std::vector<std::string> lines;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
            TextureAsset asset(GUID::Generate(), name);
            EXPECT_FALSE(asset.LoadFromData(ddsBytes)) << name;
            EXPECT_EQ(asset.GetState(), AssetState::Failed) << name;
        }
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, expected), 1u) << name;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "could not be decoded"), 0u) << name;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "Failed to create ktxTexture2"), 0u) << name;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "failed to parse SVG"), 0u) << name;
    }

    constexpr std::array<GameEngine::uint8, 4> kMagicOnly = {0x44, 0x44, 0x53, 0x20};
    std::vector<std::string> magicOnlyLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&magicOnlyLines);
        TextureAsset asset(GUID::Generate(), "short.png");
        EXPECT_FALSE(asset.LoadFromData(kMagicOnly));
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                  magicOnlyLines, std::string("Texture 'short' is DDS, ") + kExpectedSupportAdvice),
              1u);

    const std::filesystem::path tempDir = GameEngine::TestUtils::MakeUniqueTempDirectory("texture_dds_misnamed");
    std::filesystem::create_directories(tempDir);
    for (const char* fileName : {"misnamed.png", "misnamed.hdr"})
    {
        const std::filesystem::path path = tempDir / fileName;
        WriteBytesToFile(path, ddsBytes);
        std::vector<std::string> diskLines;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&diskLines);
            TextureAsset asset(GUID::Generate(), path);
            EXPECT_FALSE(asset.Load()) << fileName;
            EXPECT_EQ(asset.GetState(), AssetState::Failed) << fileName;
        }
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(diskLines, expected), 1u) << fileName;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(diskLines, "could not be decoded"), 0u) << fileName;
    }

    std::error_code removeError;
    std::filesystem::remove_all(tempDir, removeError);
}

TEST(TextureDdsRefusal, NonDdsCorruptBytesDoNotReportDds)
{
    constexpr std::array<GameEngine::uint8, 8> kCorruptBytes = {'N', 'O', 'T', 'D', 0x00, 0x01, 0x02, 0x03};
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
        TextureAsset asset(GUID::Generate(), "corrupt.png");
        EXPECT_FALSE(asset.LoadFromData(kCorruptBytes));
        EXPECT_EQ(asset.GetState(), AssetState::Failed);
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "is DDS"), 0u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "could not be decoded as an image"), 1u);
}

TEST(TextureDdsRefusal, ImportedDdsIsNotTextureAndReportsPlainRefusalOnScanAndLoad)
{
    const std::filesystem::path tempDir = GameEngine::TestUtils::MakeUniqueTempDirectory("texture_dds_import");
    std::filesystem::create_directories(tempDir);
    const std::filesystem::path ddsPath = tempDir / "diffuse.dds";
    WriteBytesToFile(ddsPath, MakeMinimalDdsHeaderBytes());

    const std::string expected = std::string("Texture 'diffuse' is DDS, ") + kExpectedSupportAdvice;

    std::vector<std::string> scanLines;
    AssetManager manager;
    AssetMetadata metadata{};
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&scanLines);
        ASSERT_TRUE(manager.Initialize(tempDir));
        manager.WaitForStartupScan();
        ASSERT_TRUE(manager.GetRegistry().TryGetAssetMetadata(ddsPath, metadata));
        GameEngine::Vector<AssetMetadata> batch;
        batch.push_back(metadata);
        (void)manager.GetRegistry().RegisterAssetMetadataBatch(std::move(batch));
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
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(loadLines, "not yet implemented"), 0u);

    manager.GetRegistry().UnregisterAsset(metadata.Guid);
    std::vector<std::string> reregisterLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&reregisterLines);
        ASSERT_TRUE(manager.GetRegistry().RegisterAsset(ddsPath));
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(reregisterLines, expected), 1u);

    manager.Shutdown();
    std::error_code removeError;
    std::filesystem::remove_all(tempDir, removeError);
}

TEST(TextureDdsRefusal, DependencyExtractorIgnoresDdsPathsAndKeepsSupportedTextures)
{
    const std::string json =
        R"({"old":"Textures/old.dds","upper":"Textures/UPPER.DDS",)"
        R"("albedo":"Textures/albedo.png","sky":"Textures/sky.hdr","detail":"Textures/detail.tga"})";
    const std::vector<std::string> refs = AssetDependencyExtractor::ExtractPathReferences(json);
    EXPECT_EQ(std::find(refs.begin(), refs.end(), "Textures/old.dds"), refs.end());
    EXPECT_EQ(std::find(refs.begin(), refs.end(), "Textures/UPPER.DDS"), refs.end());
    EXPECT_NE(std::find(refs.begin(), refs.end(), "Textures/albedo.png"), refs.end());
    EXPECT_NE(std::find(refs.begin(), refs.end(), "Textures/sky.hdr"), refs.end());
    EXPECT_NE(std::find(refs.begin(), refs.end(), "Textures/detail.tga"), refs.end());
}
