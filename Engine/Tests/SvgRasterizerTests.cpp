#include "Assets/SvgRasterizer.h"
#include "Assets/TextureAsset.h"
#include "Image/Encode.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "ProcessThreadCount.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace GameEngine
{
namespace
{

TEST(SvgRasterizerTests, ParsesAndClampsPerAssetRasterSize)
{
    uint32 size = 256;
    EXPECT_TRUE(ParseSvgRasterSizeMeta("1024", size));
    EXPECT_EQ(size, 1024u);

    EXPECT_TRUE(ParseSvgRasterSizeMeta("1", size));
    EXPECT_EQ(size, kMinSvgRasterSize);

    EXPECT_TRUE(ParseSvgRasterSizeMeta("999999", size));
    EXPECT_EQ(size, kMaxSvgRasterSize);
}

TEST(SvgRasterizerTests, RejectsMalformedPerAssetRasterSize)
{
    uint32 size = 512;
    EXPECT_FALSE(ParseSvgRasterSizeMeta("", size));
    EXPECT_FALSE(ParseSvgRasterSizeMeta("1024px", size));
    EXPECT_FALSE(ParseSvgRasterSizeMeta("-32", size));
    EXPECT_EQ(size, 512u);
}

TEST(SvgRasterizerTests, CalculatesAspectPreservingRasterDimensions)
{
    uint32 width = 0;
    uint32 height = 0;

    EXPECT_TRUE(CalculateSvgRasterDimensions(20.0f, 10.0f, 80.0f, width, height));
    EXPECT_EQ(width, 80u);
    EXPECT_EQ(height, 40u);

    EXPECT_TRUE(CalculateSvgRasterDimensions(10.0f, 20.0f, 80.0f, width, height));
    EXPECT_EQ(width, 40u);
    EXPECT_EQ(height, 80u);

    EXPECT_TRUE(CalculateSvgRasterDimensions(1000.0f, 333.0f, 512.0f, width, height));
    EXPECT_EQ(width, 512u);
    EXPECT_EQ(height, 170u);

    EXPECT_FALSE(CalculateSvgRasterDimensions(0.0f, 10.0f, 80.0f, width, height));
}

TEST(SvgRasterizerTests, RasterizesToExplicitLongestAxisSize)
{
    constexpr const char* svg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="10" viewBox="0 0 20 10">)"
        R"(<rect width="20" height="10" fill="#fff"/></svg>)";

    float32 sourceWidth = 0.0f;
    float32 sourceHeight = 0.0f;
    if (!GetSvgSourceSize(svg, sourceWidth, sourceHeight))
        GTEST_SKIP() << "ThorVG is not available in this build";
    EXPECT_FLOAT_EQ(sourceWidth, 20.0f);
    EXPECT_FLOAT_EQ(sourceHeight, 10.0f);

    SvgRasterizedImage image;
    ASSERT_TRUE(RasterizeSvgToRgbaAtSize(svg, 80.0f, image));

    EXPECT_EQ(image.Width, 80u);
    EXPECT_EQ(image.Height, 40u);
    EXPECT_EQ(image.DataSize, 80u * 40u * 4u);
    EXPECT_NE(image.Data.get(), nullptr);
}

// The thread-count child exits with this code when the build has no ThorVG.
constexpr int kChildExitWithoutLibrary = 3;

// Callers spread SVG documents over the engine's job workers, so the library
// rasterizes on the calling thread and starts no threads of its own.
TEST(SvgRasterizerTests, RasterizingStartsNoThreadsOfItsOwn)
{
    constexpr const char* svg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><rect width="8" height="8" fill="#fff"/></svg>)";

    // A child process, so the library's one-time start falls inside the count
    // whatever earlier tests of this suite rasterized.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    bool libraryMissing = false;
    const auto passedOrLibraryMissing = [&libraryMissing](int status)
    {
        libraryMissing = ::testing::ExitedWithCode(kChildExitWithoutLibrary)(status);
        return libraryMissing || ::testing::ExitedWithCode(0)(status);
    };
    EXPECT_EXIT(
        {
            const size_t before = TestUtils::CountProcessThreads();
            SvgRasterizedImage image;
            const bool rasterized = RasterizeSvgToRgbaAtSize(svg, 64.0f, image);
            const size_t after = TestUtils::CountProcessThreads();
            std::fprintf(stderr, "threads before %zu, after %zu, rasterized %d\n", before, after, rasterized ? 1 : 0);
            // The library probe of the other tests comes after the count: it starts the library.
            float32 sourceWidth = 0.0f;
            float32 sourceHeight = 0.0f;
            if (!rasterized && !GetSvgSourceSize(svg, sourceWidth, sourceHeight))
                std::_Exit(kChildExitWithoutLibrary);
            std::_Exit(!rasterized || before == 0 ? 2 : (after > before ? 1 : 0));
        },
        passedOrLibraryMissing, "");
    if (libraryMissing)
        GTEST_SKIP() << "ThorVG is not available in this build";
}

constexpr uint32 kEmbeddedImageSide = 16;
constexpr float32 kEmbeddedImageRasterPixels = 64.0f;
constexpr int kRasterThreads = 8;
constexpr int kRastersPerThread = 200;

// A 32 x 32 SVG: a dark square under four 16 x 16 PNG images in data URIs. Each
// image pixel is (16 x, 16 y, 128).
std::string MakeSvgWithEmbeddedImages()
{
    std::vector<uint8_t> rgba(static_cast<size_t>(kEmbeddedImageSide) * kEmbeddedImageSide * 4u);
    for (uint32 y = 0; y < kEmbeddedImageSide; ++y)
    {
        for (uint32 x = 0; x < kEmbeddedImageSide; ++x)
        {
            uint8_t* pixel = rgba.data() + (static_cast<size_t>(y) * kEmbeddedImageSide + x) * 4u;
            pixel[0] = static_cast<uint8_t>(x * 16u);
            pixel[1] = static_cast<uint8_t>(y * 16u);
            pixel[2] = 128;
            pixel[3] = 255;
        }
    }
    const std::string png = Base64Encode(Image::EncodePng(rgba, kEmbeddedImageSide, kEmbeddedImageSide));
    std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">)"
                      R"(<rect width="32" height="32" fill="#204060"/>)";
    for (const char* x : {"0", "16"})
    {
        for (const char* y : {"0", "16"})
        {
            svg += std::string(R"(<image width="16" height="16" x=")") + x + R"(" y=")" + y +
                   R"(" href="data:image/png;base64,)" + png + R"("/>)";
        }
    }
    return svg + "</svg>";
}

// One job of RasterizeFromManyThreadsAgainstReference: waits for `start`, then
// adds each raster of `svg` that fails or differs from `reference` to `mismatches`.
void RasterizeAndCompare(const std::string& svg, const SvgRasterizedImage& reference, const std::atomic<bool>& start,
                         std::atomic<int>& mismatches)
{
    while (!start.load(std::memory_order_acquire))
        std::this_thread::yield();
    for (int i = 0; i < kRastersPerThread; ++i)
    {
        SvgRasterizedImage image;
        const bool same = RasterizeSvgToRgbaAtSize(svg, kEmbeddedImageRasterPixels, image) &&
                          image.DataSize == reference.DataSize &&
                          std::equal(image.Data.get(), image.Data.get() + image.DataSize, reference.Data.get());
        if (!same)
            mismatches.fetch_add(1, std::memory_order_relaxed);
    }
}

// Rasterizes `svg` from kRasterThreads jobs at once on as many pool workers and
// compares each raster with one made alone. Returns 0 when all are equal, 2 when
// the reference fails, 3 when it shows no image and 4 when a raster fails or differs.
int RasterizeFromManyThreadsAgainstReference(const std::string& svg)
{
    SvgRasterizedImage reference;
    if (!RasterizeSvgToRgbaAtSize(svg, kEmbeddedImageRasterPixels, reference))
        return 2;
    // Raster pixel (16, 16) is pixel (8, 8) of the first image, (128, 128, 128),
    // not the square's (0x20, 0x40, 0x60).
    const uint8* pixel = reference.Data.get() + (16u * reference.Width + 16u) * 4u;
    if (pixel[0] == 0x20 && pixel[1] == 0x40 && pixel[2] == 0x60)
        return 3;

    std::atomic<int> mismatches{0};
    std::atomic<bool> start{false};
    ::JobSystem::WorkStealingThreadPool pool(kRasterThreads);
    ::JobSystem::JobCounter counter;
    for (int t = 0; t < kRasterThreads; ++t)
        pool.Run([&svg, &reference, &start, &mismatches] { RasterizeAndCompare(svg, reference, start, mismatches); },
                 counter);
    start.store(true, std::memory_order_release);
    pool.Wait(counter);
    std::fprintf(stderr, "rasters that failed or differed: %d of %d\n", mismatches.load(), kRasterThreads * kRastersPerThread);
    return mismatches.load() == 0 ? 0 : 4;
}

// Engine job workers rasterize SVG documents at the same time. A document with
// embedded images goes through the library's process-wide list of image loaders,
// so each raster must equal the one made alone. A child process, so a crash
// reads as a failure and the suite goes on.
TEST(SvgRasterizerTests, DocumentsWithEmbeddedImagesRasterizeFromManyThreadsAtOnce)
{
    const std::string svg = MakeSvgWithEmbeddedImages();
    float32 probeWidth = 0.0f;
    float32 probeHeight = 0.0f;
    if (!GetSvgSourceSize(svg, probeWidth, probeHeight))
        GTEST_SKIP() << "ThorVG is not available in this build";

    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(std::_Exit(RasterizeFromManyThreadsAgainstReference(svg)), ::testing::ExitedWithCode(0), "");
}

// A UI draws one SVG at many on-screen sizes, so the loaded asset keeps its
// source and rasterizes it again at any requested size.
TEST(SvgRasterizerTests, TextureAssetRasterizesItsSvgSourceAtEachRequestedSize)
{
    constexpr const char* svg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="20" height="10" viewBox="0 0 20 10">)"
        R"(<rect width="20" height="10" fill="#fff"/></svg>)";
    float32 probeWidth = 0.0f;
    float32 probeHeight = 0.0f;
    if (!GetSvgSourceSize(svg, probeWidth, probeHeight))
        GTEST_SKIP() << "ThorVG is not available in this build";

    TextureAsset asset(GUID::Generate(), "icon.svg");
    const std::string text(svg);
    ASSERT_TRUE(asset.LoadFromData(Vector<uint8>(text.begin(), text.end())));
    const std::shared_ptr<const TextureAsset::SvgSource> source = asset.SnapshotSvgSource();
    ASSERT_NE(source, nullptr);
    EXPECT_EQ(source->Text, text);
    EXPECT_FLOAT_EQ(source->Width, 20.0f);
    EXPECT_FLOAT_EQ(source->Height, 10.0f);

    SvgRasterizedImage small;
    ASSERT_TRUE(RasterizeSvgToRgbaAtDimensions(source->Text, 32, 16, small));
    EXPECT_EQ(small.Width, 32u);
    EXPECT_EQ(small.Height, 16u);

    SvgRasterizedImage large;
    ASSERT_TRUE(RasterizeSvgToRgbaAtDimensions(source->Text, 80, 40, large));
    EXPECT_EQ(large.Width, 80u);
    EXPECT_EQ(large.Height, 40u);

    // A box of another aspect gets a raster of exactly that box.
    SvgRasterizedImage square;
    ASSERT_TRUE(RasterizeSvgToRgbaAtDimensions(source->Text, 15, 15, square));
    EXPECT_EQ(square.Width, 15u);
    EXPECT_EQ(square.Height, 15u);
    EXPECT_EQ(square.DataSize, 15u * 15u * 4u);

    SvgRasterizedImage empty;
    EXPECT_FALSE(RasterizeSvgToRgbaAtDimensions(source->Text, 0, 15, empty));

    // Unloading drops the asset's source; a snapshot taken before stays whole.
    asset.Unload();
    EXPECT_EQ(asset.SnapshotSvgSource(), nullptr);
    EXPECT_EQ(source->Text, text);
}

// A drawn-size raster holds the picture's coverage of each pixel. A "#" of
// four crossing strokes in one path: the rasterizer alone adds the coverage of
// two strokes where they cross (and errs on single edges), so the raster is
// checked against the same picture made 16 times larger and averaged down.
TEST(SvgRasterizerTests, DimensionRasterHoldsTheCoverageOfCrossingStrokes)
{
    constexpr const char* svg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32" viewBox="0 0 32 32" fill="none">)"
        R"(<path d="M4 20.175H28M4 11.8265H28M11.824 4L11.824 28M20.1725 4L20.1724 28" stroke="white")"
        R"( stroke-width="2" stroke-linecap="round"/></svg>)";
    float32 probeWidth = 0.0f;
    float32 probeHeight = 0.0f;
    if (!GetSvgSourceSize(svg, probeWidth, probeHeight))
        GTEST_SKIP() << "ThorVG is not available in this build";

    constexpr uint32 kSize = 16;
    constexpr uint32 kScale = 16;
    SvgRasterizedImage raster;
    ASSERT_TRUE(RasterizeSvgToRgbaAtDimensions(svg, kSize, kSize, raster));
    SvgRasterizedImage fine;
    ASSERT_TRUE(RasterizeSvgToRgbaAtDimensions(svg, kSize * kScale, kSize * kScale, fine));

    int worst = 0;
    for (uint32 y = 0; y < kSize; ++y)
        for (uint32 x = 0; x < kSize; ++x)
        {
            uint32 alpha = 0;
            for (uint32 sy = 0; sy < kScale; ++sy)
                for (uint32 sx = 0; sx < kScale; ++sx)
                    alpha += fine.Data[((size_t(y) * kScale + sy) * fine.Width + x * kScale + sx) * 4 + 3];
            const int reference = int((alpha + kScale * kScale / 2) / (kScale * kScale));
            worst = std::max(worst, std::abs(int(raster.Data[(size_t(y) * kSize + x) * 4 + 3]) - reference));
        }
    EXPECT_LE(worst, 8) << "alpha levels off the averaged reference";
}

} // namespace
} // namespace GameEngine
