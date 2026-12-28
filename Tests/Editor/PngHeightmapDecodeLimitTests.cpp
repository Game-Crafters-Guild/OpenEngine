// A 16-bit PNG heightmap decodes whole, so one past the decoder's limit is refused at the terrain's
// decode with the fix, which the Terrain inspector's Base section shows as "The heightmap does not
// decode: ...". Over a live registry and the terrain service, as the inspector resolves it.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "EngineLogCapture.h"
#include "Image/Encode.h"
#include "Logger/Logger.h"
#include "ScopedShippedContent.h"
#include "TerrainECS/TerrainService.h"

#include "../TestTempDir.h"
#include "SharedEditorEngineTest.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;

namespace
{

class PngHeightmapDecodeLimitTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        if (!TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Initialize();

        s_Root = TestUtils::MakeUniqueTempDirectory("png_heightmap_decode_limit");
        std::filesystem::create_directories(s_Root);
        AssetSourceDesc source{};
        source.Alias = "pngheightmaplimit";
        source.Root = s_Root;
        source.AuthoritativeDbFile = s_Root / "AssetDatabase.assetdb";
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        EditorTesting::UnmountAssetSource("pngheightmaplimit");
        std::error_code ec;
        std::filesystem::remove_all(s_Root, ec);
    }

    static std::filesystem::path s_Root;
};

std::filesystem::path PngHeightmapDecodeLimitTests::s_Root;

std::array<char, 4> BigEndian(uint32 value)
{
    return {static_cast<char>(value >> 24), static_cast<char>(value >> 16), static_cast<char>(value >> 8),
            static_cast<char>(value)};
}

TEST_F(PngHeightmapDecodeLimitTests, APngPastTheDecodersLimitIsRefusedWithTheExportThatWorks)
{
    // The signature and header of a 40000 x 40000 16-bit grayscale PNG: the size is all the limit
    // reads, and the decoder refuses it before it would allocate. The reason and the warning name the file as the
    // disk spells it.
    const std::filesystem::path path = s_Root / "Lidar.png";
    {
        std::ofstream out(path, std::ios::binary);
        out.write("\x89PNG\r\n\x1a\n", 8);
        out.write(BigEndian(13).data(), 4);
        out.write("IHDR", 4);
        out.write(BigEndian(40000).data(), 4);
        out.write(BigEndian(40000).data(), 4);
        const char rest[5] = {16, 0, 0, 0, 0};
        out.write(rest, 5);
        out.write(BigEndian(0).data(), 4);
    }
    const GUID guid = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(path);
    ASSERT_FALSE(guid.IsNull());

    auto& terrain = TerrainECS::TerrainService::Get();
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        EXPECT_EQ(terrain.ResolveHeightmapAsset(guid), nullptr);
        Logger::Log::Flush();
    }
    const std::string reason = terrain.GetHeightmapDecodeError(guid);
    EXPECT_NE(reason.find("the PNG Lidar.png is 40000 x 40000"), std::string::npos) << reason;
    EXPECT_NE(reason.find("export the heightmap as .r32"), std::string::npos) << reason;
    const std::string named = "heightmap Lidar.png (";
    EXPECT_TRUE(std::any_of(warnings.begin(), warnings.end(),
                            [&named](const std::string& line) { return line.find(named) != std::string::npos; }))
        << "the warning does not name Lidar.png";
}

TEST_F(PngHeightmapDecodeLimitTests, AHeightmapInAnotherImageFormatStillDecodes)
{
    // A 4 x 4 8-bit grayscale TGA: the image decoder reads it, and the PNG limit is not its concern.
    const std::filesystem::path path = s_Root / "hills.tga";
    {
        std::ofstream out(path, std::ios::binary);
        const unsigned char header[18] = {0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 4, 0, 8, 0};
        out.write(reinterpret_cast<const char*>(header), sizeof(header));
        for (int i = 0; i < 16; ++i)
            out.put(static_cast<char>(i * 16));
    }
    const GUID guid = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(path);
    ASSERT_FALSE(guid.IsNull());

    auto& terrain = TerrainECS::TerrainService::Get();
    const auto decoded = terrain.ResolveHeightmapAsset(guid);
    ASSERT_NE(decoded, nullptr) << terrain.GetHeightmapDecodeError(guid);
    EXPECT_EQ(decoded->GetWidth(), 4u);
    EXPECT_EQ(terrain.GetHeightmapDecodeError(guid), "");
}

// An exported game's PNG heightmap is in the packed file alone: the size check and the decode read it there, to the
// samples of the same PNG read loose.
TEST_F(PngHeightmapDecodeLimitTests, APngHeightmapThatOnlyThePackedFileHoldsDecodesToTheLooseSamples)
{
    std::vector<uint8_t> rgba;
    for (uint8_t i = 0; i < 16; ++i)
        rgba.insert(rgba.end(), {static_cast<uint8_t>(i * 16), static_cast<uint8_t>(i * 16), static_cast<uint8_t>(i * 16), 255});
    const std::vector<uint8_t> png = Image::EncodePng(rgba, 4, 4);
    const std::filesystem::path loose = s_Root / "ridge_loose.png";
    const std::filesystem::path packed = s_Root / "ridge_packed.png";
    for (const std::filesystem::path& path : {loose, packed})
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    }
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID looseGuid = assets.ResolveAssetGuid(loose);
    const GUID packedGuid = assets.ResolveAssetGuid(packed);
    ASSERT_FALSE(looseGuid.IsNull());
    ASSERT_FALSE(packedGuid.IsNull());

    auto& terrain = TerrainECS::TerrainService::Get();
    const auto looseField = terrain.ResolveHeightmapAsset(looseGuid);
    ASSERT_NE(looseField, nullptr) << terrain.GetHeightmapDecodeError(looseGuid);
    ASSERT_EQ(looseField->GetWidth(), 4u);
    EXPECT_GT(looseField->GetSample(3, 3), looseField->GetSample(0, 0));

    std::filesystem::remove(packed);
    const FileSystem::ScopedShippedContent content(s_Root.parent_path() / (s_Root.filename().string() + ".gepak"), s_Root,
                                                   {{"ridge_packed.png", png}});
    const auto packedField = terrain.ResolveHeightmapAsset(packedGuid);
    ASSERT_NE(packedField, nullptr) << terrain.GetHeightmapDecodeError(packedGuid);
    ASSERT_EQ(packedField->GetWidth(), 4u);
    ASSERT_EQ(packedField->GetHeight(), 4u);
    for (uint32 z = 0; z < 4; ++z)
        for (uint32 x = 0; x < 4; ++x)
            EXPECT_EQ(packedField->GetSample(x, z), looseField->GetSample(x, z)) << x << ", " << z;
}

} // namespace
