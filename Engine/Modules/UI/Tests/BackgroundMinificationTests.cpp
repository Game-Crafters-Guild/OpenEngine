#include "Assets/AssetManager.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"
#include "UI/BackgroundImageCache.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/UIManager.h"
#include "UIPixelReadback.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>

#include <gtest/gtest.h>

using namespace GameEngine;

TEST(BackgroundMinificationTests, SmallBackgroundPreservesTheAreaAverage)
{
    SharedDeviceReleaseRetirement retirement;
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    const TestUtils::ScopedTempDir source{TestUtils::MakeUniqueTempDirectory("ui-minification")};
    const std::filesystem::path path = source.Path() / "stripes.tga";
    {
        // One white column followed by three black columns: 25% linear white.
        // At 8:1 minification, sampling only level zero hits stripe edges and
        // returns base-level black or white instead of averaging the footprint.
        std::ofstream file(path, std::ios::binary);
        std::array<uint8_t, 18> header{};
        header[2] = 2; // uncompressed true color
        header[12] = 64;
        header[14] = 64;
        header[16] = 32;
        header[17] = 0x28; // top origin, eight alpha bits
        file.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x)
            {
                const uint8_t value = (x % 4 == 0) ? uint8_t{255} : uint8_t{0};
                const std::array<uint8_t, 4> pixel = {value, value, value, uint8_t{255}};
                file.write(reinterpret_cast<const char*>(pixel.data()), static_cast<std::streamsize>(pixel.size()));
            }
    }
    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(source.Path(), &readQueue));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(path));
    const GUID guid = assets.GetRegistry().GetAssetGUID(path);
    ASSERT_TRUE(assets.LoadAssetAsync(guid, AssetLoadPriority::Normal).get());

    UIManager ui(device, &assets);
    ui.SetLayoutSizeOverride(800, 600);
    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(UIParsing::XMLParser::ParseLayoutFromString(
        "<uielement id='root'><uielement id='icon'/><uielement id='point' class='ui-bg-point-filter'/>"
        "<uielement id='trilinear'/></uielement>",
        root));
    ui.SetRoot(std::move(root));
    Stylesheet sheet;
    ASSERT_TRUE(UIParsing::CSSParser::ParseStylesFromString(
        "#root {width:800px;height:600px;flex-direction:row;background-color:#204080;}"
        "#icon, #point {width:8px;height:8px;background-image:url('stripes.tga');background-size:contain;}"
        "#trilinear {width:48px;height:48px;background-image:url('stripes.tga');background-size:contain;}",
        sheet));
    ui.AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
    ui.BackgroundImages().EnsureUploaded(guid);
    UiRgHarness graph(device);
    for (int frame = 0; frame < 3; ++frame)
    {
        ui.Update(1.0f / 60.0f, true);
        DriveUiRender(ui, graph);
    }
    const auto image = UITesting::RenderUiToBytes(ui, UI::UITargetSpace::EncodedSrgb());
    ASSERT_FALSE(image.empty());
    // sRGB encoding of 25% linear white is 137/255. Check several interior
    // pixels so a fortunate sample phase cannot hide missing minification.
    for (uint32_t y = 2; y < 6; ++y)
        for (uint32_t x = 2; x < 6; ++x)
        {
            const auto pixel = UITesting::PixelAt(image, x, y);
            EXPECT_NEAR(pixel.R, 137, 5) << x << "," << y;
            EXPECT_NEAR(pixel.G, 137, 5);
            EXPECT_NEAR(pixel.B, 137, 5);
            // Pixel centers of an 8x8 quad land on integer 64px texel seams, so a
            // +/-1 ULP UV step selects either a black (0) or white (255) base texel;
            // non-grayscale #root ensures an undrawn quad cannot match grayscale.
            const auto point = UITesting::PixelAt(image, x + 8, y);
            EXPECT_TRUE(point.R == 0 || point.R == 255)
                << "Explicit point filtering must keep base-level texels, got R=" << point.R;
            EXPECT_EQ(point.G, point.R);
            EXPECT_EQ(point.B, point.R);
        }

    // At 64/48 (~1.33:1, LOD ~0.42), trilinear filtering blends mip 0's black gap (0)
    // with mip 1's filtered average, lifting the darkest interior pixel well above black
    // while keeping bright peaks above mip 1 alone.
    int minChannel = 255;
    int maxChannel = 0;
    for (uint32_t x = 20; x < 60; ++x)
    {
        const auto sample = UITesting::PixelAt(image, x, 24);
        minChannel = std::min(minChannel, sample.R);
        maxChannel = std::max(maxChannel, sample.R);
    }
    EXPECT_GT(minChannel, 40) << "Trilinear minification must blend mip 1 into mip 0's black gaps (max=" << maxChannel << ")";
    EXPECT_GT(maxChannel, 190) << "min=" << minChannel;
}
