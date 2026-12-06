// Texture import cook: format selection, mip math, gamma-correct downsampling,
// normal renormalization, swizzle baking, BCn encode + KTX2 loader roundtrip,
// and cook determinism. Headless — no GPU device, no AssetManager (CookTexture
// is a pure function; the derived-cache integration is exercised at runtime).

#include <gtest/gtest.h>

#include "Assets/AssetDecodeGate.h"
#include "Assets/AssetRegistry.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Assets/TextureCookWorkers.h"
#include "BlockCompression/BC7.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "StagedTestPaths.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(GE_HAVE_KTX)
#include <ktx.h>
#include <vulkan/vulkan_core.h>
#endif

using namespace GameEngine;

namespace
{

// Minimal uncompressed 32-bit TGA (top-left origin) — stb-decodable without
// linking an encoder. Pixels are tightly-packed RGBA8, converted to BGRA here.
std::vector<uint8> MakeTga(uint32 width, uint32 height, const std::vector<uint8>& rgba)
{
    std::vector<uint8> tga(18, 0);
    tga[2] = 2; // uncompressed true-color
    tga[12] = static_cast<uint8>(width & 0xFF);
    tga[13] = static_cast<uint8>((width >> 8) & 0xFF);
    tga[14] = static_cast<uint8>(height & 0xFF);
    tga[15] = static_cast<uint8>((height >> 8) & 0xFF);
    tga[16] = 32;   // bits per pixel
    tga[17] = 0x20; // top-left origin
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i)
    {
        const uint8* px = rgba.data() + i * 4;
        tga.push_back(px[2]); // B
        tga.push_back(px[1]); // G
        tga.push_back(px[0]); // R
        tga.push_back(px[3]); // A
    }
    return tga;
}

// Minimal flat (non-RLE) Radiance .hdr — stb decodes plain RGBE scanlines.
std::vector<uint8> MakeHdr(uint32 width, uint32 height, float r, float g, float b)
{
    std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " + std::to_string(height) +
                         " +X " + std::to_string(width) + "\n";
    std::vector<uint8> hdr(header.begin(), header.end());
    // RGBE encode (shared exponent).
    const float maxc = std::max(r, std::max(g, b));
    uint8 rgbe[4] = {0, 0, 0, 0};
    if (maxc >= 1e-32f)
    {
        int e = 0;
        const float scale = std::frexp(maxc, &e) * 256.0f / maxc;
        rgbe[0] = static_cast<uint8>(r * scale);
        rgbe[1] = static_cast<uint8>(g * scale);
        rgbe[2] = static_cast<uint8>(b * scale);
        rgbe[3] = static_cast<uint8>(e + 128);
    }
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i)
        hdr.insert(hdr.end(), rgbe, rgbe + 4);
    return hdr;
}

TextureCookInputs MakeInputs(TextureCookUsage usage, TextureColorSpace cs,
                             bool mips = true, uint32 mipLimit = 0)
{
    TextureCookInputs in;
    in.Settings.Usage = usage;
    in.Settings.MipsEnabled = mips;
    in.Settings.MipLimit = mipLimit;
    in.ColorSpace = cs;
    return in;
}

// ── Format selection ─────────────────────────────────────────────────────────

TEST(TextureCookResolve, SharedInputsRejectInvalidCoverageInsteadOfDefaultingItAway)
{
    for (const std::string compression : {"none", "bc1", "bc4", "bc5", "bc6h"})
    {
        TextureCookInputs inputs;
        std::string error;
        const bool ok = ResolveTextureCookInputs(".tga", [&](const char* key, std::string& value) {
            if (std::strcmp(key, kTextureCompressionMetaKey) == 0) value = compression;
            else if (std::strcmp(key, kTextureAlphaCoverageMetaKey) == 0) value = "1";
            else if (std::strcmp(key, kTextureAlphaCutoffMetaKey) == 0) value = "0.5000000596046448";
            else return false;
            return true;
        }, inputs, error);
        EXPECT_EQ(ok, compression == "none") << compression;
        EXPECT_EQ(error.empty(), ok);
        if (ok)
        {
            EXPECT_TRUE(inputs.Settings.PreserveAlphaCoverage);
            EXPECT_EQ(inputs.Settings.AlphaCoverageCutoff, std::nextafter(0.5f, 1.0f));
        }
    }
}

TEST(TextureCookResolve, AutoMapsUsageToFormat)
{
    TextureCookSettings s;
    s.Usage = TextureCookUsage::Color;
    EXPECT_EQ(ResolveTextureCookOutput(s, false, true, true), TextureCookOutput::BC7);
    s.Usage = TextureCookUsage::Normal;
    EXPECT_EQ(ResolveTextureCookOutput(s, false, true, true), TextureCookOutput::BC5);
    s.Usage = TextureCookUsage::Mask;
    EXPECT_EQ(ResolveTextureCookOutput(s, false, true, true), TextureCookOutput::BC4);
    s.Usage = TextureCookUsage::Packed;
    EXPECT_EQ(ResolveTextureCookOutput(s, false, true, true), TextureCookOutput::BC7);
}

TEST(TextureCookResolve, AutoUnknownUsageStaysUncompressed)
{
    TextureCookSettings s; // Usage = Auto
    EXPECT_EQ(ResolveTextureCookOutput(s, false, true, true), TextureCookOutput::Uncompressed);
}

TEST(TextureCookResolve, AutoNeverPicksBc1)
{
    // BC1 is an explicit size-critical opt-in (gradient banding risk); no
    // usage may resolve to it implicitly.
    TextureCookSettings s;
    for (auto usage : {TextureCookUsage::Auto, TextureCookUsage::Color, TextureCookUsage::Normal,
                       TextureCookUsage::Mask, TextureCookUsage::Packed})
    {
        s.Usage = usage;
        EXPECT_NE(ResolveTextureCookOutput(s, false, true, true), TextureCookOutput::BC1);
        EXPECT_NE(ResolveTextureCookOutput(s, true, true, true), TextureCookOutput::BC1);
    }
}

TEST(TextureCookResolve, HdrSourceResolvesToBc6h)
{
    TextureCookSettings s;
    for (auto usage : {TextureCookUsage::Auto, TextureCookUsage::Color})
    {
        s.Usage = usage;
        EXPECT_EQ(ResolveTextureCookOutput(s, true, true, true), TextureCookOutput::BC6H);
    }
}

TEST(TextureCookResolve, ExplicitCompressionWins)
{
    TextureCookSettings s;
    s.Usage = TextureCookUsage::Color;
    s.Compression = TextureCookCompression::BC1;
    EXPECT_EQ(ResolveTextureCookOutput(s, false, true, true), TextureCookOutput::BC1);
    s.Compression = TextureCookCompression::None;
    EXPECT_EQ(ResolveTextureCookOutput(s, false, true, true), TextureCookOutput::Uncompressed);
}

TEST(TextureCookResolve, BcDegradesToUncompressedWithoutDeviceOrEncoder)
{
    TextureCookSettings s;
    s.Usage = TextureCookUsage::Color;
    EXPECT_EQ(ResolveTextureCookOutput(s, false, /*deviceSupportsBC=*/false, true),
              TextureCookOutput::Uncompressed);
    EXPECT_EQ(ResolveTextureCookOutput(s, false, true, /*encoderAvailable=*/false),
              TextureCookOutput::Uncompressed);
    s.Compression = TextureCookCompression::BC7;
    EXPECT_EQ(ResolveTextureCookOutput(s, false, false, true), TextureCookOutput::Uncompressed);
}

// Every desktop host cooks BC: vcpkg.json installs bc7e and DirectXTex on
// Windows, Linux and macOS, and the Editor's import cook and the export's package
// cook encode through them. A host build without either (a platform missing from
// the manifest's gate, or a quiet find_package in Engine/CMakeLists.txt failing)
// resolves every texture to RGBA8, four times the bytes of BC7, and nothing else
// says so.
TEST(TextureCookEncoder, DesktopHostsCompileTheBcEncoder)
{
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
    EXPECT_TRUE(IsTextureCookEncoderAvailable());
#else
    GTEST_SKIP() << "BC is cooked on desktop hosts only";
#endif
}

// ── Usage lattice ────────────────────────────────────────────────────────────

constexpr TextureCookUsage kAllUsages[] = {TextureCookUsage::Auto, TextureCookUsage::Color,
                                          TextureCookUsage::Normal, TextureCookUsage::Mask,
                                          TextureCookUsage::Packed};

TEST(TextureCookUsageLattice, DataUsagesWidenAndNeverNarrow)
{
    using U = TextureCookUsage;
    EXPECT_EQ(WidenTextureCookUsage(U::Auto, U::Mask), U::Mask);
    EXPECT_EQ(WidenTextureCookUsage(U::Mask, U::Packed), U::Packed);
    EXPECT_EQ(WidenTextureCookUsage(U::Packed, U::Mask), U::Packed);
    EXPECT_EQ(WidenTextureCookUsage(U::Packed, U::Auto), U::Packed);
    for (const U usage : kAllUsages)
        EXPECT_EQ(WidenTextureCookUsage(usage, usage), usage);
}

TEST(TextureCookUsageLattice, ColourAndNormalConflictWithEveryOtherUsageButAuto)
{
    using U = TextureCookUsage;
    for (const U other : {U::Color, U::Normal})
    {
        EXPECT_EQ(WidenTextureCookUsage(U::Auto, other), other);
        EXPECT_EQ(WidenTextureCookUsage(other, U::Auto), other);
    }
    EXPECT_FALSE(WidenTextureCookUsage(U::Color, U::Normal).has_value());
    EXPECT_FALSE(WidenTextureCookUsage(U::Color, U::Mask).has_value());
    EXPECT_FALSE(WidenTextureCookUsage(U::Color, U::Packed).has_value());
    EXPECT_FALSE(WidenTextureCookUsage(U::Normal, U::Mask).has_value());
    EXPECT_FALSE(WidenTextureCookUsage(U::Normal, U::Packed).has_value());
}

// The order two slots bind a texture in must not decide its cook.
TEST(TextureCookUsageLattice, EveryPairWidensTheSameInEitherOrder)
{
    for (const TextureCookUsage a : kAllUsages)
        for (const TextureCookUsage b : kAllUsages)
            EXPECT_EQ(WidenTextureCookUsage(a, b), WidenTextureCookUsage(b, a))
                << static_cast<int>(a) << " " << static_cast<int>(b);
}

// ── Mip math ─────────────────────────────────────────────────────────────────

// The relief march reads one channel, R, of a height map that is linear data: a single-channel
// cook (BC4) and a UNORM upload, never the source-extension sRGB guess a PNG would get.
TEST(TextureCookSlotUsage, HeightMapCooksSingleChannelAndUploadsLinear)
{
    EXPECT_EQ(TextureCookUsageForMaterialSlot(HashStringId("heightMap")), TextureCookUsage::Mask);
    EXPECT_TRUE(IsLinearTextureSlot(HashStringId("heightMap")));
    EXPECT_EQ(TextureCookUsageSlotName(HashStringId("heightMap")), "heightMap");
}

TEST(TextureCookMips, FullChainCounts)
{
    TextureCookSettings s;
    EXPECT_EQ(ComputeTextureCookMipCount(16, 16, s), 5u);
    EXPECT_EQ(ComputeTextureCookMipCount(1, 1, s), 1u);
    EXPECT_EQ(ComputeTextureCookMipCount(256, 1, s), 9u);  // non-square chains to 1x1
    EXPECT_EQ(ComputeTextureCookMipCount(100, 30, s), 7u); // NPOT: 100->50->25->12->6->3->1
}

TEST(TextureCookMips, DisabledAndLimited)
{
    TextureCookSettings s;
    s.MipsEnabled = false;
    EXPECT_EQ(ComputeTextureCookMipCount(256, 256, s), 1u);
    s.MipsEnabled = true;
    s.MipLimit = 3;
    EXPECT_EQ(ComputeTextureCookMipCount(256, 256, s), 3u);
    s.MipLimit = 99; // clamps to the natural chain
    EXPECT_EQ(ComputeTextureCookMipCount(256, 256, s), 9u);
}

// ── Meta round-trips + cook key ──────────────────────────────────────────────

TEST(TextureCookMeta, ParseFormatsRoundTrip)
{
    for (auto c : {TextureCookCompression::BC1, TextureCookCompression::BC4,
                   TextureCookCompression::BC5, TextureCookCompression::BC6H,
                   TextureCookCompression::BC7, TextureCookCompression::None})
    {
        TextureCookCompression parsed{};
        EXPECT_TRUE(ParseTextureCookCompressionMeta(TextureCookCompressionMetaValue(c), parsed));
        EXPECT_EQ(parsed, c);
    }
    TextureCookCompression parsed = TextureCookCompression::BC7;
    EXPECT_FALSE(ParseTextureCookCompressionMeta("auto", parsed));
    EXPECT_FALSE(ParseTextureCookCompressionMeta("", parsed));
    EXPECT_FALSE(ParseTextureCookCompressionMeta("astc", parsed));

    for (auto u : {TextureCookUsage::Color, TextureCookUsage::Normal, TextureCookUsage::Mask,
                   TextureCookUsage::Packed})
    {
        TextureCookUsage parsedU{};
        EXPECT_TRUE(ParseTextureCookUsageMeta(TextureCookUsageMetaValue(u), parsedU));
        EXPECT_EQ(parsedU, u);
    }
}

TEST(TextureCookKey, ConfigHashKeysEveryInput)
{
    const TextureCookInputs base = MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB);
    const uint64 h0 = ComputeTextureCookConfigHash(base, TextureCookOutput::BC7);
    EXPECT_EQ(h0, ComputeTextureCookConfigHash(base, TextureCookOutput::BC7)); // stable

    TextureCookInputs v = base;
    v.Settings.Compression = TextureCookCompression::BC1;
    EXPECT_NE(ComputeTextureCookConfigHash(v, TextureCookOutput::BC7), h0);
    v = base;
    v.Settings.Usage = TextureCookUsage::Mask;
    EXPECT_NE(ComputeTextureCookConfigHash(v, TextureCookOutput::BC7), h0);
    v = base;
    v.Settings.MipsEnabled = false;
    EXPECT_NE(ComputeTextureCookConfigHash(v, TextureCookOutput::BC7), h0);
    v = base;
    v.Settings.MipLimit = 4;
    EXPECT_NE(ComputeTextureCookConfigHash(v, TextureCookOutput::BC7), h0);
    v = base;
    v.ColorSpace = TextureColorSpace::Linear;
    EXPECT_NE(ComputeTextureCookConfigHash(v, TextureCookOutput::BC7), h0);
    v = base;
    std::memcpy(v.Swizzle, "rrra", 4);
    EXPECT_NE(ComputeTextureCookConfigHash(v, TextureCookOutput::BC7), h0);
    EXPECT_NE(ComputeTextureCookConfigHash(base, TextureCookOutput::Uncompressed), h0);
}

TEST(TextureCookKey, SourceHashSeparatesContent)
{
    const uint8 a[] = {1, 2, 3, 4};
    const uint8 b[] = {1, 2, 3, 5};
    EXPECT_NE(ComputeTextureCookSourceHash(a, sizeof(a)), ComputeTextureCookSourceHash(b, sizeof(b)));
    EXPECT_EQ(ComputeTextureCookSourceHash(a, sizeof(a)), ComputeTextureCookSourceHash(a, sizeof(a)));
}

// The registry's whole-file hash, read through a fixed buffer, is the cook key: the same FNV-1a-64 as the
// bytes, over several buffers and a short tail. The literals pin the key that names every cooked artifact on disk.
TEST(TextureCookKey, TheRegistrysWholeFileHashIsTheBytesHash)
{
    const AssetRegistry registry;
    const uint8 a[] = {'a'};
    EXPECT_EQ(ComputeTextureCookSourceHash(a, sizeof(a)), 0xaf63dc4c8601ec8cull);
    std::vector<uint8> bytes(3 * 64 * 1024 + 17);
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<uint8>(i * 131 + 7);
    const std::filesystem::path file = std::filesystem::path(testing::TempDir()) / "TextureCookSourceFileHash.bin";
    {
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    EXPECT_EQ(ComputeTextureCookSourceHash(bytes.data(), bytes.size()), 0x301b23bcec777fd6ull);
    EXPECT_EQ(registry.TryGetWholeFileHash(file), std::optional<uint64_t>(0x301b23bcec777fd6ull));
    std::filesystem::remove(file);
    EXPECT_EQ(registry.TryGetWholeFileHash(file), std::nullopt);
}

#if defined(GE_HAVE_KTX)

// Load cooked KTX2 bytes through the production loader.
bool LoadCooked(const std::vector<uint8>& ktx2, TextureAsset& asset)
{
    Vector<uint8> bytes(ktx2.begin(), ktx2.end());
    return asset.LoadFromData(bytes);
}

// ── Gamma-correct downsampling ───────────────────────────────────────────────

TEST(TextureCookFilter, SrgbDownsampleAveragesInLinearSpace)
{
    // 2x2 white/black checker -> 1x1. Linear-space average is 0.5 -> sRGB
    // encode ~= 188. A naive byte average would land at ~128 (the classic
    // "mips get dark" bug).
    std::vector<uint8> rgba = {255, 255, 255, 255, 0, 0, 0, 255,
                               0, 0, 0, 255, 255, 255, 255, 255};
    const std::vector<uint8> tga = MakeTga(2, 2, rgba);

    std::vector<uint8> cooked;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga",
                            MakeInputs(TextureCookUsage::Auto, TextureColorSpace::SRGB),
                            TextureCookOutput::Uncompressed, cooked, error))
        << error;

    TextureAsset asset(GUID::Null(), "cooktest.ktx2");
    ASSERT_TRUE(LoadCooked(cooked, asset));
    ASSERT_EQ(asset.GetMipmapLevels(), 2u);
    ASSERT_EQ(asset.GetFormat(), TextureFormat::RGBA8);
    EXPECT_EQ(asset.GetColorSpace(), TextureColorSpace::SRGB);

    const auto& chain = asset.GetMipChain();
    ASSERT_EQ(chain.size(), 2u);
    const uint8* mip1 = asset.GetPixelData() + chain[1].Offset;
    EXPECT_GE(mip1[0], 183) << "sRGB downsample must average in linear space";
    EXPECT_LE(mip1[0], 193);
    EXPECT_EQ(mip1[3], 255);
}

TEST(TextureCookFilter, LinearDownsampleAveragesBytes)
{
    std::vector<uint8> rgba = {255, 255, 255, 255, 0, 0, 0, 255,
                               0, 0, 0, 255, 255, 255, 255, 255};
    const std::vector<uint8> tga = MakeTga(2, 2, rgba);

    std::vector<uint8> cooked;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga",
                            MakeInputs(TextureCookUsage::Auto, TextureColorSpace::Linear),
                            TextureCookOutput::Uncompressed, cooked, error))
        << error;

    TextureAsset asset(GUID::Null(), "cooktest.ktx2");
    ASSERT_TRUE(LoadCooked(cooked, asset));
    EXPECT_EQ(asset.GetColorSpace(), TextureColorSpace::Linear);
    const auto& chain = asset.GetMipChain();
    ASSERT_EQ(chain.size(), 2u);
    const uint8* mip1 = asset.GetPixelData() + chain[1].Offset;
    EXPECT_GE(mip1[0], 125);
    EXPECT_LE(mip1[0], 131);
}

// ── Normal renormalization ───────────────────────────────────────────────────

TEST(TextureCookFilter, NormalUsageRenormalizesMips)
{
    // Two normals tilted ±45° about X average to (0, 0, 0.707) — a shortened
    // vector that flattens relief at distance if left unnormalized (mip B would
    // sit at ~218). Renormalization must restore unit length: (0, 0, 1).
    std::vector<uint8> rgba = {218, 128, 218, 255, 37, 128, 218, 255,
                               218, 128, 218, 255, 37, 128, 218, 255};
    const std::vector<uint8> tga = MakeTga(2, 2, rgba);

    std::vector<uint8> cooked;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga",
                            MakeInputs(TextureCookUsage::Normal, TextureColorSpace::Linear),
                            TextureCookOutput::Uncompressed, cooked, error))
        << error;

    TextureAsset asset(GUID::Null(), "cooktest.ktx2");
    ASSERT_TRUE(LoadCooked(cooked, asset));
    const auto& chain = asset.GetMipChain();
    ASSERT_EQ(chain.size(), 2u);
    const uint8* mip1 = asset.GetPixelData() + chain[1].Offset;
    EXPECT_GE(mip1[2], 250) << "renormalized filtered normal must point +Z (unnormalized would be ~218)";
    EXPECT_NEAR(mip1[0], 128, 3);
    EXPECT_NEAR(mip1[1], 128, 3);
}

// ── Normal maps: the variance companion ──────────────────────────────────────

// A one-texel checker of two normals tilted +-30 degrees about X: every 2x2 footprint averages
// to length L = cos(30) = 0.866, so sigma = sqrt((1 - L) / L) = 0.393 stores 100.
std::vector<uint8> MakeNormalChecker(uint32 size)
{
    std::vector<uint8> rgba(static_cast<size_t>(size) * size * 4);
    for (uint32 y = 0; y < size; ++y)
        for (uint32 x = 0; x < size; ++x)
        {
            uint8* px = rgba.data() + (static_cast<size_t>(y) * size + x) * 4;
            px[0] = 128;
            px[1] = ((x + y) & 1u) ? 64 : 191;
            px[2] = 238;
            px[3] = 255;
        }
    return rgba;
}

// Only an Auto-compressed normal map with mips gets a companion; a hand-set BC5 reads zero
// variance, as does any texture of another type. The companion re-keys the artifact.
TEST(TextureCookNormalVariance, OnlyAnAutoNormalMapWithMipsHasACompanion)
{
    TextureCookInputs inputs = MakeInputs(TextureCookUsage::Normal, TextureColorSpace::Linear);
    EXPECT_TRUE(HasNormalVarianceCompanion(inputs, TextureCookOutput::BC5));
    EXPECT_FALSE(HasNormalVarianceCompanion(inputs, TextureCookOutput::Uncompressed));
    TextureCookInputs explicitBc5 = inputs;
    explicitBc5.Settings.Compression = TextureCookCompression::BC5;
    EXPECT_FALSE(HasNormalVarianceCompanion(explicitBc5, TextureCookOutput::BC5));
    EXPECT_NE(ComputeTextureCookConfigHash(inputs, TextureCookOutput::BC5),
              ComputeTextureCookConfigHash(explicitBc5, TextureCookOutput::BC5));
    TextureCookInputs noMips = inputs;
    noMips.Settings.MipsEnabled = false;
    EXPECT_FALSE(HasNormalVarianceCompanion(noMips, TextureCookOutput::BC5));
    EXPECT_FALSE(HasNormalVarianceCompanion(MakeInputs(TextureCookUsage::Mask, TextureColorSpace::Linear),
                                            TextureCookOutput::BC5));
}

// The cook writes a BC4 companion at half the normal map's extent (the resolution rule: normal
// mip 0 has zero variance, so level j holds mip j + 1). The checker shortens at mip 1 and 2.
TEST(TextureCookNormalVariance, ANormalMapCooksAHalfResolutionBc4CompanionThatShortensAtMip1And2)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    constexpr uint32 kSize = 16;
    const std::vector<uint8> tga = MakeTga(kSize, kSize, MakeNormalChecker(kSize));
    const TextureCookInputs inputs = MakeInputs(TextureCookUsage::Normal, TextureColorSpace::Linear);
    const TextureCookOutput output = ResolveTextureCookOutput(inputs.Settings, false, true, true);
    ASSERT_EQ(output, TextureCookOutput::BC5);

    std::vector<uint8> cooked;
    std::vector<uint8> companionBytes;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "checker.tga", ".tga", inputs, output, cooked, error, {},
                            nullptr, &companionBytes))
        << error;
    ASSERT_FALSE(companionBytes.empty()) << "a normal map must cook a variance companion";
    TextureAsset parent(GUID::Null(), "parent.ktx2");
    ASSERT_TRUE(LoadCooked(cooked, parent));
    EXPECT_EQ(parent.GetFormat(), TextureFormat::BC5) << "the direction stays BC5";
    TextureAsset companion(GUID::Null(), "companion.ktx2");
    ASSERT_TRUE(LoadCooked(companionBytes, companion));
    ASSERT_EQ(companion.GetFormat(), TextureFormat::BC4);
    EXPECT_EQ(companion.GetWidth(), kSize / 2);
    EXPECT_EQ(companion.GetHeight(), kSize / 2);
    const auto& chain = companion.GetMipChain();
    ASSERT_EQ(chain.size(), parent.GetMipChain().size() - 1);
    for (uint32 level = 0; level < 2; ++level)
    {
        const uint32 extent = (kSize / 2) >> level;
        std::vector<uint8> decoded;
        ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC4, extent, extent,
                                            companion.GetPixelData() + chain[level].Offset, chain[level].Size,
                                            decoded));
        for (uint32 texel = 0; texel < extent * extent; ++texel)
            ASSERT_NEAR(decoded[texel * 4], 100, 2) << "normal mip " << level + 1 << " texel " << texel;
    }

    std::vector<uint8> noCompanion;
    TextureCookInputs explicitBc5 = inputs;
    explicitBc5.Settings.Compression = TextureCookCompression::BC5;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "checker.tga", ".tga", explicitBc5, output, cooked, error, {},
                            nullptr, &noCompanion))
        << error;
    EXPECT_TRUE(noCompanion.empty()) << "a hand-set BC5 has no companion";
}

// ── Mip-chain golden ─────────────────────────────────────────────────────────

namespace
{
// 37x23 with varying alpha: the odd extents reach the filters' edge taps, and the
// alpha separates the color path's alpha weighting from the data path's.
std::vector<uint8> MakeMipGoldenPattern()
{
    std::vector<uint8> rgba(37u * 23u * 4u);
    for (uint32 y = 0; y < 23; ++y)
        for (uint32 x = 0; x < 37; ++x)
        {
            uint8* px = rgba.data() + (static_cast<size_t>(y) * 37 + x) * 4;
            px[0] = static_cast<uint8>(x * 37 + y * 91);
            px[1] = static_cast<uint8>(x * x + 3 * y);
            px[2] = static_cast<uint8>((x ^ y) * 11);
            px[3] = static_cast<uint8>(x * 7 + y * 13);
        }
    return rgba;
}

uint64 HashMipChain(const std::vector<TextureCookMipLevel>& chain)
{
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    for (const TextureCookMipLevel& level : chain)
        hash = Hashing::Fnv1a64(level.Bytes.data(), level.Bytes.size(), hash);
    return hash;
}

uint64 HashGoldenChain(bool isFloat, bool srgb)
{
    const std::vector<uint8> pattern = MakeMipGoldenPattern();
    TextureCookMipLevel base;
    base.Width = 37;
    base.Height = 23;
    if (isFloat)
    {
        std::vector<float> texels(pattern.size());
        for (size_t i = 0; i < pattern.size(); ++i)
            texels[i] = static_cast<float>(pattern[i]) / 64.0f;
        base.Bytes.resize(texels.size() * sizeof(float));
        std::memcpy(base.Bytes.data(), texels.data(), base.Bytes.size());
    }
    else
    {
        base.Bytes = pattern;
    }
    const TextureCookSettings settings;
    std::vector<TextureCookMipLevel> chain{base};
    EXPECT_TRUE(BuildTextureCookMipChain(chain, ComputeTextureCookMipCount(37, 23, settings), isFloat, srgb,
                                         settings));
    EXPECT_EQ(chain.size(), 6u);
    return HashMipChain(chain);
}
} // namespace

TEST(TextureCookFilter, MipChainBytesMatchGolden)
{
    // Recorded on Windows x64 with stb_image_resize2 2.10; ImageTests pins the
    // same bytes. A changed hash is a changed cook output for every texture: a
    // change that means it changes the stbir version key or the recipe hash too,
    // never only these constants.
    EXPECT_EQ(HashGoldenChain(false, true), 0x9763e30eb4d47a5cull) << "8-bit sRGB";
    EXPECT_EQ(HashGoldenChain(false, false), 0xc3ea2747e3b97022ull) << "8-bit linear";
    EXPECT_EQ(HashGoldenChain(true, false), 0x814873443db92b10ull) << "float linear";
}

// ── Swizzle baking ───────────────────────────────────────────────────────────

TEST(TextureCookSwizzle, BakedIntoPayload)
{
    // Source R=200, G=10; swizzle "gggg" must land G in every output channel.
    std::vector<uint8> rgba(4 * 4 * 4);
    for (size_t i = 0; i < 16; ++i)
    {
        rgba[i * 4 + 0] = 200;
        rgba[i * 4 + 1] = 10;
        rgba[i * 4 + 2] = 60;
        rgba[i * 4 + 3] = 255;
    }
    const std::vector<uint8> tga = MakeTga(4, 4, rgba);

    TextureCookInputs in = MakeInputs(TextureCookUsage::Auto, TextureColorSpace::Linear,
                                      /*mips=*/false);
    std::memcpy(in.Swizzle, "gggg", 4);

    std::vector<uint8> cooked;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in,
                            TextureCookOutput::Uncompressed, cooked, error))
        << error;

    TextureAsset asset(GUID::Null(), "cooktest.ktx2");
    ASSERT_TRUE(LoadCooked(cooked, asset));
    const uint8* px = asset.GetPixelData();
    EXPECT_EQ(px[0], 10);
    EXPECT_EQ(px[1], 10);
    EXPECT_EQ(px[2], 10);
    EXPECT_EQ(px[3], 10);
}

// ── Determinism ──────────────────────────────────────────────────────────────

TEST(TextureCookDeterminism, UncompressedCookIsByteIdentical)
{
    std::vector<uint8> rgba(16 * 16 * 4);
    for (size_t i = 0; i < rgba.size(); ++i)
        rgba[i] = static_cast<uint8>((i * 7) & 0xFF);
    const std::vector<uint8> tga = MakeTga(16, 16, rgba);
    const TextureCookInputs in = MakeInputs(TextureCookUsage::Auto, TextureColorSpace::SRGB);

    std::vector<uint8> cookedA, cookedB;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::Uncompressed,
                            cookedA, error)) << error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::Uncompressed,
                            cookedB, error)) << error;
    ASSERT_EQ(cookedA.size(), cookedB.size());
    EXPECT_EQ(std::memcmp(cookedA.data(), cookedB.data(), cookedA.size()), 0);
}

TEST(TextureCookDeterminism, Bc7CookIsByteIdentical)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    std::vector<uint8> rgba(16 * 16 * 4);
    for (size_t i = 0; i < rgba.size(); ++i)
        rgba[i] = static_cast<uint8>((i * 13) & 0xFF);
    const std::vector<uint8> tga = MakeTga(16, 16, rgba);
    const TextureCookInputs in = MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB);

    std::vector<uint8> cookedA, cookedB;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::BC7,
                            cookedA, error)) << error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::BC7,
                            cookedB, error)) << error;
    ASSERT_EQ(cookedA.size(), cookedB.size());
    EXPECT_EQ(std::memcmp(cookedA.data(), cookedB.data(), cookedA.size()), 0);
}

// One tightly-packed level, content varying strongly along Y so a band written
// at the wrong offset cannot coincidentally hold the right bytes.
TextureCookMipLevel MakeLevel(uint32 width, uint32 height, bool isFloat)
{
    TextureCookMipLevel level;
    level.Width = width;
    level.Height = height;
    const float spanX = static_cast<float>(std::max(1u, width - 1));
    const float spanY = static_cast<float>(std::max(1u, height - 1));

    if (isFloat)
    {
        std::vector<float> pixels(static_cast<size_t>(width) * height * 4);
        for (uint32 y = 0; y < height; ++y)
        {
            for (uint32 x = 0; x < width; ++x)
            {
                float* px = pixels.data() + (static_cast<size_t>(y) * width + x) * 4;
                px[0] = 0.05f + 3.0f * (static_cast<float>(y) / spanY);
                px[1] = 0.05f + 1.5f * (static_cast<float>(x) / spanX);
                px[2] = 0.5f;
                px[3] = 1.0f;
            }
        }
        const auto* bytes = reinterpret_cast<const uint8*>(pixels.data());
        level.Bytes.assign(bytes, bytes + pixels.size() * sizeof(float));
        return level;
    }

    level.Bytes.resize(static_cast<size_t>(width) * height * 4);
    for (uint32 y = 0; y < height; ++y)
    {
        for (uint32 x = 0; x < width; ++x)
        {
            uint8* px = level.Bytes.data() + (static_cast<size_t>(y) * width + x) * 4;
            px[0] = static_cast<uint8>(20 + (210.0f * static_cast<float>(y)) / spanY);
            px[1] = static_cast<uint8>(30 + (180.0f * static_cast<float>(x)) / spanX);
            px[2] = static_cast<uint8>(128);
            px[3] = 255;
        }
    }
    return level;
}

// Band size is a latency knob, not a quality one: the tight per-band payloads
// must concatenate into exactly the bytes a single whole-level Compress
// produces. That byte-exactness is the whole safety argument for banding (BCn
// blocks encode independently, and every band starts on
// a block-row boundary), so it is asserted directly rather than inferred —
// every level of a full mip chain down to 1x1, encoded three ways: as one
// whole-level call, at the cook's default granularity, and at maximum banding
// (one block per band, so even a 2x1 level bands).
//
// Levels are synthesized rather than downsampled because the property under test
// is per-level band assembly; building them directly hits the awkward extents
// (partial right column, partial bottom block row, 2x1, 1x1) exactly.
//
// This covers the ENCODER's band assembly. That the cook actually encodes in
// bands — rather than passing a whole-level granularity — is what
// TextureCookCancel.PreemptsEncodeInProgress pins, by cancelling one mid-level.
TEST(TextureCookDeterminism, BandedEncodeMatchesWholeLevel)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    struct BandCase
    {
        TextureCookOutput Output;
        uint32 Width;
        uint32 Height;
        bool IsFloat;
    };
    const BandCase cases[] = {
        // Odd on both axes (partial right block column AND partial bottom block
        // row) and past kTextureCookBandBlocks, so the DEFAULT granularity is
        // genuinely multi-band here — 1056 base blocks over 512.
        {TextureCookOutput::BC1, 130, 126, false},
        {TextureCookOutput::BC4, 130, 126, false},
        // BC7 is what the cook picks for color, and by far the costliest per
        // block: same odd geometry, at a size the suite can afford.
        {TextureCookOutput::BC7, 66, 62, false},
        {TextureCookOutput::BC5, 66, 62, false},
        // Float source: band offsets are byte arithmetic over the row pitch, so
        // the 16-byte pixel pitch is its own case.
        {TextureCookOutput::BC6H, 34, 30, true},
    };

    // Above any level's block count here, so the band loop issues exactly one
    // Compress over the full level — the whole-level call being differenced.
    constexpr uint32 kWholeLevelBand = 1u << 24;

    for (const auto& c : cases)
    {
        TextureCookSettings fullChain; // mips on, no limit
        const uint32 levels = ComputeTextureCookMipCount(c.Width, c.Height, fullChain);
        ASSERT_GT(levels, 1u);

        uint32 w = c.Width, h = c.Height;
        for (uint32 level = 0; level < levels; ++level)
        {
            const TextureCookMipLevel src = MakeLevel(w, h, c.IsFloat);
            const std::string where = "output " + std::to_string(static_cast<int>(c.Output)) +
                                      " level " + std::to_string(level) + " (" +
                                      std::to_string(w) + "x" + std::to_string(h) + ")";

            std::vector<uint8> whole, defaultBand, maxBand;
            std::string error;
            ASSERT_TRUE(CompressTextureCookLevel(src, c.IsFloat, c.Output, kWholeLevelBand, whole,
                                                 error))
                << where << ": " << error;
            ASSERT_FALSE(whole.empty()) << where;
            ASSERT_TRUE(CompressTextureCookLevel(src, c.IsFloat, c.Output, /*bandBlocks=*/1, maxBand,
                                                 error))
                << where << ": " << error;

            // The default granularity only adds information on a level it
            // actually splits; below that it IS the whole-level call, and BC7 /
            // BC6H levels are too costly to encode for nothing.
            const uint32 blocks = ((w + 3) / 4) * ((h + 3) / 4);
            if (blocks > kTextureCookBandBlocks)
            {
                ASSERT_TRUE(CompressTextureCookLevel(src, c.IsFloat, c.Output, /*bandBlocks=*/0,
                                                     defaultBand, error))
                    << where << ": " << error;
                ASSERT_EQ(defaultBand.size(), whole.size()) << where;
                EXPECT_EQ(std::memcmp(defaultBand.data(), whole.data(), whole.size()), 0)
                    << where << ": default granularity differs from the whole-level encode";
            }

            ASSERT_EQ(maxBand.size(), whole.size()) << where;
            EXPECT_EQ(std::memcmp(maxBand.data(), whole.data(), whole.size()), 0)
                << where << ": one-block bands differ from the whole-level encode";

            w = std::max(w / 2u, 1u);
            h = std::max(h / 2u, 1u);
        }
    }
}

// ── BCn encode + loader roundtrips ───────────────────────────────────────────

std::vector<uint8> GradientTga(uint32 size)
{
    std::vector<uint8> rgba(static_cast<size_t>(size) * size * 4);
    for (uint32 y = 0; y < size; ++y)
    {
        for (uint32 x = 0; x < size; ++x)
        {
            uint8* px = rgba.data() + (static_cast<size_t>(y) * size + x) * 4;
            px[0] = static_cast<uint8>((x * 255) / (size - 1));
            px[1] = static_cast<uint8>((y * 255) / (size - 1));
            px[2] = 90;
            px[3] = 255;
        }
    }
    return MakeTga(size, size, rgba);
}

struct BcRoundtripCase
{
    TextureCookOutput Output;
    TextureFormat ExpectedFormat;
    uint32 ExpectedChannels;
    uint64 ExpectedMip0Bytes; // 16x16 = 4x4 blocks
};

TEST(TextureCookBc, RoundtripsThroughKtx2Loader)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    const std::vector<uint8> tga = GradientTga(16);
    const BcRoundtripCase cases[] = {
        {TextureCookOutput::BC7, TextureFormat::BC7, 4, 16 * 16},
        {TextureCookOutput::BC5, TextureFormat::BC5, 2, 16 * 16},
        {TextureCookOutput::BC4, TextureFormat::BC4, 1, 16 * 8},
        {TextureCookOutput::BC1, TextureFormat::BC1, 4, 16 * 8},
    };
    for (const auto& c : cases)
    {
        std::vector<uint8> cooked;
        std::string error;
        ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga",
                                MakeInputs(TextureCookUsage::Auto, TextureColorSpace::SRGB),
                                c.Output, cooked, error))
            << error << " (output " << static_cast<int>(c.Output) << ")";

        TextureAsset asset(GUID::Null(), "cooktest.ktx2");
        ASSERT_TRUE(LoadCooked(cooked, asset)) << "output " << static_cast<int>(c.Output);
        EXPECT_EQ(asset.GetFormat(), c.ExpectedFormat);
        EXPECT_TRUE(asset.IsBlockCompressed());
        EXPECT_EQ(asset.GetChannels(), c.ExpectedChannels);
        EXPECT_EQ(asset.GetMipmapLevels(), 5u);
        const auto& chain = asset.GetMipChain();
        ASSERT_EQ(chain.size(), 5u);
        EXPECT_EQ(chain[0].Size, c.ExpectedMip0Bytes) << "output " << static_cast<int>(c.Output);
        EXPECT_EQ(chain[0].Offset, 0u);
    }
}

TEST(TextureCookBc, HdrCooksToBc6hLinear)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    const std::vector<uint8> hdr = MakeHdr(8, 8, 2.5f, 1.0f, 0.25f);
    std::vector<uint8> cooked;
    std::string error;
    ASSERT_TRUE(CookTexture(hdr.data(), hdr.size(), "fixture.hdr", ".hdr",
                            MakeInputs(TextureCookUsage::Auto, TextureColorSpace::Linear),
                            TextureCookOutput::BC6H, cooked, error))
        << error;

    TextureAsset asset(GUID::Null(), "cooktest.ktx2");
    ASSERT_TRUE(LoadCooked(cooked, asset));
    EXPECT_EQ(asset.GetFormat(), TextureFormat::BC6H);
    EXPECT_TRUE(asset.IsBlockCompressed());
    EXPECT_EQ(asset.GetColorSpace(), TextureColorSpace::Linear);
    EXPECT_EQ(asset.GetMipmapLevels(), 4u); // 8,4,2,1
    // BC6H: 16 bytes per 4x4 block -> 8x8 = 4 blocks.
    EXPECT_EQ(asset.GetMipChain()[0].Size, 4u * 16u);
}

// The gradient-banding argument behind "Auto never picks BC1", in numbers:
// encode a smooth low-frequency gradient (the classic stylized-content case)
// to BC1 and BC7, decode both, and compare max per-pixel error. BC1's 5:6:5
// endpoints + 4-level interpolation band visibly; BC7 stays near-lossless.
//
TEST(TextureCookQuality, Bc1BandsOnSmoothGradientsBc7DoesNot)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    constexpr uint32 kSize = 64;
    std::vector<uint8> rgba(static_cast<size_t>(kSize) * kSize * 4);
    for (uint32 y = 0; y < kSize; ++y)
    {
        for (uint32 x = 0; x < kSize; ++x)
        {
            uint8* px = rgba.data() + (static_cast<size_t>(y) * kSize + x) * 4;
            // Slow diagonal ramp over a mid-tone band: the worst case for
            // 4-level BC1 interpolation, gentle for BC7.
            const float t = (x + y) / float(2 * kSize - 2);
            px[0] = static_cast<uint8>(96.0f + 48.0f * t);
            px[1] = static_cast<uint8>(104.0f + 40.0f * t);
            px[2] = static_cast<uint8>(112.0f + 32.0f * t);
            px[3] = 255;
        }
    }
    const std::vector<uint8> tga = MakeTga(kSize, kSize, rgba);
    const TextureCookInputs in = MakeInputs(TextureCookUsage::Color, TextureColorSpace::Linear,
                                            /*mips=*/false);

    auto maxError = [&](TextureCookOutput out, TextureFormat fmt) -> int {
        std::vector<uint8> cooked;
        std::string error;
        EXPECT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, out, cooked, error)) << error;
        TextureAsset asset(GUID::Null(), "cooktest.ktx2");
        EXPECT_TRUE(LoadCooked(cooked, asset));
        EXPECT_EQ(asset.GetFormat(), fmt);
        std::vector<uint8> decoded;
        EXPECT_TRUE(DecodeBlockPayloadRGBA8(fmt, kSize, kSize, asset.GetPixelData(),
                                            static_cast<size_t>(asset.GetMipChain()[0].Size),
                                            decoded));
        int worst = 0;
        for (size_t i = 0; i < decoded.size(); ++i)
        {
            if (i % 4 == 3)
                continue; // alpha
            worst = std::max(worst, std::abs(int(decoded[i]) - int(rgba[i])));
        }
        return worst;
    };

    const int bc7Err = maxError(TextureCookOutput::BC7, TextureFormat::BC7);
    const int bc1Err = maxError(TextureCookOutput::BC1, TextureFormat::BC1);
    EXPECT_LE(bc7Err, 2) << "BC7 must be near-lossless on smooth gradients";
    EXPECT_GT(bc1Err, bc7Err) << "if BC1 matches BC7 here, revisit the Auto bias";
    // Not asserting a big BC1 bound — encoder-dependent — but record it.
    RecordProperty("bc1MaxError", bc1Err);
    RecordProperty("bc7MaxError", bc7Err);
}

// ── BC7 against DirectXTex's full search, on photographic content ─────────────
//
// BC7 is encoded by bc7e at its `slow` profile, chosen because it is closer to the
// source than DirectXTex's full search on every measure taken, at a small fraction
// of the time (design `designs/assets/texture-cook-speed.md`). These pin that
// choice on two 256x256 crops of a CC0 photographic albedo (provenance in
// Engine/Tests/Fixtures/ASSET_PROVENANCE.md): level-0 PSNR and the worst 4x4
// block's RMSE at or better than DirectXTex's full search, and on a cut-out no
// more alpha-test flips. The references were measured with DirectXTex 2026-05-07's
// full search through this cook's band encode (CompressTextureCookLevel at
// TEX_COMPRESS_DEFAULT); a search that drops modes, the mode-6-only quick encode
// among them, fails them.

// The fixture's pixels as RGBA8, decoded through the cook itself (no mips, no
// compression), so the encoder sees exactly what a cook of the file would.
TextureCookMipLevel LoadFixtureLevel(const char* name)
{
    const std::filesystem::path path = TestPaths::StagedRoot() / "Engine/Tests/Fixtures" / name;
    std::ifstream in(path, std::ios::binary);
    const std::vector<uint8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    TextureCookMipLevel level;
    EXPECT_FALSE(bytes.empty()) << "fixture not staged: " << path.string();
    if (bytes.empty())
        return level;
    std::vector<uint8> cooked;
    std::string error;
    EXPECT_TRUE(CookTexture(bytes.data(), bytes.size(), "fixture.png", ".png",
                            MakeInputs(TextureCookUsage::Auto, TextureColorSpace::Linear, /*mips=*/false),
                            TextureCookOutput::Uncompressed, cooked, error))
        << error;
    TextureAsset asset(GUID::Null(), "fixture.ktx2");
    EXPECT_TRUE(LoadCooked(cooked, asset));
    level.Width = asset.GetWidth();
    level.Height = asset.GetHeight();
    level.Bytes.assign(asset.GetPixelData(), asset.GetPixelData() + static_cast<size_t>(level.Width) * level.Height * 4);
    return level;
}

std::vector<uint8> EncodeAndDecodeBC7(const TextureCookMipLevel& level, std::vector<uint8>* payloadOut = nullptr)
{
    std::vector<uint8> payload, decoded;
    std::string error;
    EXPECT_TRUE(CompressTextureCookLevel(level, /*isFloat=*/false, TextureCookOutput::BC7, /*bandBlocks=*/0, payload,
                                         error))
        << error;
    EXPECT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC7, level.Width, level.Height, payload.data(), payload.size(),
                                        decoded));
    if (payloadOut)
        *payloadOut = payload;
    return decoded;
}

double RgbPsnr(const std::vector<uint8>& source, const std::vector<uint8>& decoded)
{
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = 0; i < source.size(); ++i)
    {
        if (i % 4 == 3)
            continue;
        const double d = static_cast<double>(source[i]) - static_cast<double>(decoded[i]);
        sum += d * d;
        ++count;
    }
    const double mse = sum / static_cast<double>(count);
    return mse == 0.0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

// The largest RGB RMSE of any 4x4 block: a PSNR can hide a few badly fitted blocks.
double WorstBlockRgbRmse(const TextureCookMipLevel& level, const std::vector<uint8>& decoded)
{
    double worst = 0.0;
    for (uint32 by = 0; by < level.Height / 4; ++by)
    {
        for (uint32 bx = 0; bx < level.Width / 4; ++bx)
        {
            double sum = 0.0;
            for (uint32 y = by * 4; y < by * 4 + 4; ++y)
                for (uint32 x = bx * 4; x < bx * 4 + 4; ++x)
                    for (uint32 c = 0; c < 3; ++c)
                    {
                        const size_t i = (static_cast<size_t>(y) * level.Width + x) * 4 + c;
                        const double d = static_cast<double>(level.Bytes[i]) - static_cast<double>(decoded[i]);
                        sum += d * d;
                    }
            worst = std::max(worst, std::sqrt(sum / 48.0));
        }
    }
    return worst;
}

TEST(TextureCookQuality, Bc7MatchesTheFullSearchOnPhotographicAlbedo)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    // DirectXTex full search on this fixture: 44.27 dB, worst block RMSE 6.28.
    constexpr double kFullSearchPsnr = 44.27;
    constexpr double kFullSearchWorstBlock = 6.28;

    const TextureCookMipLevel level = LoadFixtureLevel("bc7_albedo_256.png");
    ASSERT_EQ(level.Width, 256u);
    std::vector<uint8> payload;
    const std::vector<uint8> decoded = EncodeAndDecodeBC7(level, &payload);
    ASSERT_EQ(decoded.size(), level.Bytes.size());

    const double psnr = RgbPsnr(level.Bytes, decoded);
    const double worstBlock = WorstBlockRgbRmse(level, decoded);
    RecordProperty("psnr", std::to_string(psnr));
    RecordProperty("worstBlockRmse", std::to_string(worstBlock));
    EXPECT_GE(psnr, kFullSearchPsnr);
    EXPECT_LE(worstBlock, kFullSearchWorstBlock);

    // The search uses the modes the content needs, not mode 6 alone, the quick
    // encode's signature. A BC7 block's mode is the index of the lowest set bit of
    // its first byte.
    size_t notMode6 = 0;
    for (size_t block = 0; block < payload.size(); block += 16)
        notMode6 += (payload[block] & 0x7F) != 0x40 ? 1u : 0u;
    RecordProperty("blocksNotMode6", static_cast<int>(notMode6));
    EXPECT_GT(notMode6, 0u) << "every block is mode 6: the encoder ran a mode-6-only search";
}

TEST(TextureCookQuality, Bc7KeepsTheFullSearchsAlphaTestOnACutout)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    // Texels whose alpha falls on the other side of 128 after DirectXTex's full search.
    constexpr size_t kFullSearchFlips = 430;

    const TextureCookMipLevel level = LoadFixtureLevel("bc7_cutout_256.png");
    ASSERT_EQ(level.Width, 256u);
    const std::vector<uint8> decoded = EncodeAndDecodeBC7(level);
    ASSERT_EQ(decoded.size(), level.Bytes.size());

    size_t flips = 0;
    for (size_t i = 3; i < decoded.size(); i += 4)
        flips += (level.Bytes[i] >= 128) != (decoded[i] >= 128) ? 1u : 0u;
    RecordProperty("alphaTestFlips", static_cast<int>(flips));
    EXPECT_LE(flips, kFullSearchFlips);
}

TEST(TextureCookBc, MipLimitClampsChain)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    const std::vector<uint8> tga = GradientTga(16);
    std::vector<uint8> cooked;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga",
                            MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB,
                                       /*mips=*/true, /*mipLimit=*/2),
                            TextureCookOutput::BC7, cooked, error))
        << error;
    TextureAsset asset(GUID::Null(), "cooktest.ktx2");
    ASSERT_TRUE(LoadCooked(cooked, asset));
    EXPECT_EQ(asset.GetMipmapLevels(), 2u);
}

// The extents of the partial-block levels: a partial right column and bottom row, and the 2x2 and
// 1x1 tails of a chain.
constexpr std::pair<uint32, uint32> kPartialBlockExtents[] = {{6, 5}, {2, 2}, {1, 1}};

// An opaque level in which every texel differs, so a gather that pads a partial block any other
// way than edge replication changes some block.
TextureCookMipLevel PartialBlockLevel(uint32 width, uint32 height)
{
    TextureCookMipLevel level;
    level.Width = width;
    level.Height = height;
    level.Bytes.resize(static_cast<size_t>(width) * height * 4);
    for (size_t texel = 0; texel < static_cast<size_t>(width) * height; ++texel)
    {
        level.Bytes[texel * 4 + 0] = static_cast<uint8>(40 + texel * 37);
        level.Bytes[texel * 4 + 1] = static_cast<uint8>(200 - texel * 23);
        level.Bytes[texel * 4 + 2] = static_cast<uint8>(90 + texel * 11);
        level.Bytes[texel * 4 + 3] = 255;
    }
    return level;
}

// Blocks past a level's right and bottom edges (every extent that is not a
// multiple of 4, which includes every chain's 2x2 and 1x1 tails) are encoded from
// edge-replicated texels: the payload equals the encode of the same level padded
// to whole blocks by repeating its last column and row. Every texel differs, so a
// gather that fills the padding any other way changes some block.
TEST(TextureCookBc, Bc7PartialBlocksEncodeAsEdgeReplicatedBlocks)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    for (const auto& [width, height] : kPartialBlockExtents)
    {
        const std::string where = std::to_string(width) + "x" + std::to_string(height);
        const TextureCookMipLevel level = PartialBlockLevel(width, height);

        TextureCookMipLevel padded;
        padded.Width = (width + 3) & ~3u;
        padded.Height = (height + 3) & ~3u;
        padded.Bytes.resize(static_cast<size_t>(padded.Width) * padded.Height * 4);
        for (uint32 y = 0; y < padded.Height; ++y)
            for (uint32 x = 0; x < padded.Width; ++x)
                std::memcpy(&padded.Bytes[(static_cast<size_t>(y) * padded.Width + x) * 4],
                            &level.Bytes[(static_cast<size_t>(std::min(y, height - 1)) * width + std::min(x, width - 1)) * 4],
                            4);

        std::vector<uint8> partial, whole;
        std::string error;
        ASSERT_TRUE(CompressTextureCookLevel(level, /*isFloat=*/false, TextureCookOutput::BC7, 0, partial, error))
            << where << ": " << error;
        ASSERT_TRUE(CompressTextureCookLevel(padded, /*isFloat=*/false, TextureCookOutput::BC7, 0, whole, error))
            << where << ": " << error;
        EXPECT_EQ(partial, whole) << where << ": partial blocks are not encoded from edge-replicated texels";
    }
}

// A huge bandBlocks over a NARROW level is the corner where the band arithmetic
// can overflow: few blocks per row scales the row count up, and the multiply to
// pixels wraps a uint32 to 0. The band is then a zero-height image, which the
// encoder rejects (E_INVALIDARG), so an unclamped cook fails outright on a level
// it should have encoded in a single call.
TEST(TextureCookBc, HugeBandBlocksOnNarrowLevelEncodesWholeLevel)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    // Width 4 == one block per row, the worst case for the scaling above.
    constexpr uint32 kWidth = 4;
    constexpr uint32 kHeight = 64;
    const TextureCookMipLevel src = MakeLevel(kWidth, kHeight, /*isFloat=*/false);

    std::vector<uint8> whole;
    std::string error;
    ASSERT_TRUE(CompressTextureCookLevel(src, /*isFloat=*/false, TextureCookOutput::BC1,
                                         /*bandBlocks=*/1u << 24, whole, error))
        << error;
    ASSERT_FALSE(whole.empty());

    // bandHeight is bandBlockRows * 4, so it wraps to exactly 0 precisely when
    // the row count is a multiple of 2^30 — these are the values that wrap
    // bandHeight to zero, and they are the whole set of them for a
    // one-block-per-row level. (Most other huge values wrap to a merely enormous
    // bandHeight, which still encodes in a single band, so they would not
    // exercise this at all.)
    for (uint32 bandBlocks : {1u << 30, 1u << 31, 3u << 30})
    {
        std::vector<uint8> banded;
        ASSERT_TRUE(CompressTextureCookLevel(src, /*isFloat=*/false, TextureCookOutput::BC1,
                                             bandBlocks, banded, error))
            << "bandBlocks=" << bandBlocks << ": " << error;
        ASSERT_EQ(banded.size(), whole.size()) << "bandBlocks=" << bandBlocks;
        EXPECT_EQ(std::memcmp(banded.data(), whole.data(), whole.size()), 0)
            << "bandBlocks=" << bandBlocks << ": an over-large band must issue one whole-level call";
    }
}

// Block encoding is issued in horizontal bands so a cancel can preempt a level in
// progress (see CompressTextureCookLevel). That is only safe if banding is
// byte-exact, and the realistic failure mode is assembly: a wrong source offset or
// payload append order puts blocks in the wrong place. Difference the cooked
// payload against the same level encoded in ONE call — the whole-level encode has
// no assembly to get wrong, so byte-equality is a complete proof of assembly, down
// to a single-block-row offset. (Only of assembly: both arms are handed the same
// row pitch and source format, so a bug in those is invisible here.)
//
// The differential is deliberately not a decoded-error bound: how closely BC7
// tracks the source is the encoder's property, pinned by the TextureCookQuality
// tests, not the assembly's.
//
// What this adds over TextureCookDeterminism.BandedEncodeMatchesWholeLevel, which
// differences CompressTextureCookLevel directly: the whole path through
// CookTexture at its own default granularity, the KTX2 container, and the
// production loader. The extents keep that path honest — 256 wide is 64 blocks per
// row, so the default granularity is 8 block rows and the level really splits, and
// 126 rows is a multiple of neither the 32-row band nor the 4-pixel block, so the
// last band is short and its bottom block row is padded.
TEST(TextureCookBc, BandedEncodeAssemblesCorrectly)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    constexpr uint32 kWidth = 256;
    constexpr uint32 kHeight = 126;
    constexpr uint32 kLevelBlocks = ((kWidth + 3) / 4) * ((kHeight + 3) / 4);
    // A level the cook issues in one band would make the differential vacuous.
    static_assert(kLevelBlocks > kTextureCookBandBlocks,
                  "level must exceed the default band size for the cook to band it");

    std::vector<uint8> rgba(static_cast<size_t>(kWidth) * kHeight * 4);
    for (uint32 y = 0; y < kHeight; ++y)
    {
        for (uint32 x = 0; x < kWidth; ++x)
        {
            uint8* px = rgba.data() + (static_cast<size_t>(y) * kWidth + x) * 4;
            // Varies along Y within every block, so no two block rows encode to
            // the same bytes and a band read from the wrong offset cannot land on
            // a payload that happens to match.
            px[0] = static_cast<uint8>(40 + (200 * y) / (kHeight - 1));
            px[1] = static_cast<uint8>(30 + (180 * x) / (kWidth - 1));
            px[2] = static_cast<uint8>(128);
            px[3] = 255;
        }
    }
    const std::vector<uint8> tga = MakeTga(kWidth, kHeight, rgba);
    const TextureCookInputs in = MakeInputs(TextureCookUsage::Color, TextureColorSpace::Linear,
                                            /*mips=*/false);

    std::vector<uint8> cooked, cooked2;
    std::string error;
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::BC7,
                            cooked, error))
        << error;
    TextureAsset asset(GUID::Null(), "cooktest.ktx2");
    ASSERT_TRUE(LoadCooked(cooked, asset));
    ASSERT_EQ(asset.GetFormat(), TextureFormat::BC7);

    // The control: one Compress over the whole level, from the source pixels — so
    // this pins the decode the cook fed the encoder as well as the assembly. A band
    // at the level's own block count issues a single call, which is the clamp
    // TextureCookBc.HugeBandBlocksOnNarrowLevelEncodesWholeLevel pins.
    TextureCookMipLevel level;
    level.Width = kWidth;
    level.Height = kHeight;
    level.Bytes = rgba;
    std::vector<uint8> whole;
    ASSERT_TRUE(CompressTextureCookLevel(level, /*isFloat=*/false, TextureCookOutput::BC7,
                                         /*bandBlocks=*/kLevelBlocks, whole, error))
        << error;

    const auto& chain = asset.GetMipChain();
    ASSERT_EQ(chain.size(), 1u);
    ASSERT_EQ(static_cast<size_t>(chain[0].Size), whole.size());
    EXPECT_EQ(std::memcmp(asset.GetPixelData(), whole.data(), whole.size()), 0)
        << "the cook's banded payload differs from a whole-level encode of the same pixels — a "
           "band read the wrong source rows, or the bands were appended out of order";

    // And the banded encode is stable run to run.
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::BC7,
                            cooked2, error))
        << error;
    ASSERT_EQ(cooked.size(), cooked2.size());
    EXPECT_EQ(std::memcmp(cooked.data(), cooked2.data(), cooked.size()), 0);
}

// Transparent white in block 0; white with an alpha ramp up from four transparent texels in block 1;
// two transparent white columns beside two opaque orange columns in block 2.
TextureCookMipLevel TransparentWhiteBlocks()
{
    constexpr uint32 kWidth = 12;
    constexpr uint32 kHeight = 4;
    constexpr uint8 kRampStep = 8;
    // Orange (200, 120, 40, 255), packed with R in the lowest byte.
    constexpr uint32 kOpaqueOrange = 0xFF2878C8u;
    TextureCookMipLevel level;
    level.Width = kWidth;
    level.Height = kHeight;
    level.Bytes.assign(static_cast<size_t>(kWidth) * kHeight * 4, 255);
    for (uint32 y = 0; y < kHeight; ++y)
    {
        for (uint32 x = 0; x < kWidth; ++x)
        {
            uint8* px = level.Bytes.data() + (static_cast<size_t>(y) * kWidth + x) * 4;
            const uint32 block = x / 4;
            const uint32 inBlock = y * 4 + x % 4;
            if (block == 0)
                px[3] = 0;
            else if (block == 1)
                px[3] = static_cast<uint8>(inBlock < 4 ? 0u : (inBlock - 3) * kRampStep);
            else if (x % 4 < 2)
                px[3] = 0;
            else
                std::memcpy(px, &kOpaqueOrange, sizeof(kOpaqueOrange));
        }
    }
    return level;
}

// A sprite exported white under its alpha mask (issue 2237). A BC7 mode 6 or mode 7
// endpoint whose p-bit is 1 decodes a transparent endpoint under white RGB to alpha
// 1/255 (mode 6) or 4/255 (mode 7), and an HDR particle colour turns that floor
// into a visible quad. Three blocks:
//  - block 0: transparent white.
//  - block 1: white with an alpha ramp from four transparent texels up to 96, the
//    soft edge of a glow.
//  - block 2: two transparent white columns next to two opaque orange columns. An
//    opaque endpoint held at alpha 254 by its p-bit (issue 2477) is not checked here.
// Every alpha 0 source texel must decode to alpha 0. Opaque texels stay within 2
// steps of the source per channel: each colour is an exact endpoint, so only the
// encoder's own endpoint quantization (1 step) is left, and the repair never
// touches an endpoint with alpha bits. Visible ramp texels keep RGB within 5 steps
// of white: the repair lowers a transparent endpoint's RGB by one p-bit step, 4
// steps in mode 7, and the encoder's quantization adds 1.
TEST(TextureCookBc, Bc7TransparentTexelsDecodeToZeroAlpha)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    constexpr int kOpaqueBound = 2;
    constexpr int kRampRgbBound = 5;

    const TextureCookMipLevel level = TransparentWhiteBlocks();
    const uint32 width = level.Width;
    const uint32 height = level.Height;

    std::vector<uint8> payload;
    std::string error;
    ASSERT_TRUE(CompressTextureCookLevel(level, /*isFloat=*/false, TextureCookOutput::BC7,
                                         /*bandBlocks=*/0, payload, error))
        << error;
    std::vector<uint8> decoded;
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC7, width, height, payload.data(),
                                        payload.size(), decoded));
    ASSERT_EQ(decoded.size(), level.Bytes.size());

    for (uint32 y = 0; y < height; ++y)
    {
        for (uint32 x = 0; x < width; ++x)
        {
            const size_t offset = (static_cast<size_t>(y) * width + x) * 4;
            const uint8* source = level.Bytes.data() + offset;
            const uint8* result = decoded.data() + offset;
            if (source[3] == 0)
            {
                EXPECT_EQ(result[3], 0) << "transparent texel (" << x << ", " << y << ") decodes to alpha "
                                        << static_cast<int>(result[3]) << "/255";
                continue;
            }
            const int bound = source[3] == 255 ? kOpaqueBound : kRampRgbBound;
            const int channels = source[3] == 255 ? 4 : 3;
            for (int c = 0; c < channels; ++c)
                EXPECT_LE(std::abs(static_cast<int>(result[c]) - static_cast<int>(source[c])), bound)
                    << "texel (" << x << ", " << y << ") channel " << c;
        }
    }
}

// ── Cancellation ─────────────────────────────────────────────────────────────
//
// The cook polls its cancel flag before each mip level's encode AND between the
// block-row bands within a level, so a cancel preempts it at the next band
// boundary rather than at the end of a level. The first three below pin the
// contract the callers rely on: a cancelled cook reports
// kTextureCookCancelledError and yields NO bytes — which is what makes a partial
// derived-cache entry impossible, since TextureAsset writes the cache only after
// a true return. PreemptsEncodeInProgress covers the band poll itself, which is
// the only poll that can fire once a single large level is under way.

TEST(TextureCookCancel, FlagSetBeforeStartProducesNoOutput)
{
    const std::vector<uint8> tga = GradientTga(16);
    auto cancel = std::make_shared<std::atomic<bool>>(true);

    std::vector<uint8> cooked;
    std::string error;
    EXPECT_FALSE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga",
                             MakeInputs(TextureCookUsage::Auto, TextureColorSpace::Linear),
                             TextureCookOutput::Uncompressed, cooked, error, [cancel]() { return cancel && cancel->load(); }));
    EXPECT_EQ(error, std::string(kTextureCookCancelledError));
    EXPECT_TRUE(cooked.empty());
}

TEST(TextureCookCancel, FlagSetBeforeStartSkipsBlockEncode)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    const std::vector<uint8> tga = GradientTga(16);
    auto cancel = std::make_shared<std::atomic<bool>>(true);

    std::vector<uint8> cooked;
    std::string error;
    EXPECT_FALSE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga",
                             MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB),
                             TextureCookOutput::BC7, cooked, error, [cancel]() { return cancel && cancel->load(); }));
    EXPECT_EQ(error, std::string(kTextureCookCancelledError));
    EXPECT_TRUE(cooked.empty());
}

TEST(TextureCookCancel, UnsetFlagCooksIdenticallyToNoFlag)
{
    const std::vector<uint8> tga = GradientTga(16);
    auto cancel = std::make_shared<std::atomic<bool>>(false);

    std::vector<uint8> withFlag, withoutFlag;
    std::string error;
    const TextureCookInputs in = MakeInputs(TextureCookUsage::Auto, TextureColorSpace::Linear);
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::Uncompressed,
                            withFlag, error, [cancel]() { return cancel && cancel->load(); }))
        << error;
    // A null token is the not-cancellable case (synchronous load, tooling); it
    // must cook byte-identically to an unset flag.
    ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::Uncompressed,
                            withoutFlag, error))
        << error;
    ASSERT_FALSE(withFlag.empty());
    ASSERT_EQ(withFlag.size(), withoutFlag.size());
    EXPECT_EQ(std::memcmp(withFlag.data(), withoutFlag.data(), withFlag.size()), 0);
}

// The band poll is what bounds a cancel's wait once a single large level is
// under way — the case the whole banding change exists for (a 2048x2048 BC7 base
// level is one opaque Compress otherwise). With mips OFF there is exactly one
// level, so the per-level poll fires once before the encode starts and a cancel
// arriving later can ONLY be seen between bands. Cancel partway in and require
// the cook to stop well short of an uncancelled control measured here, on this
// machine and build.
TEST(TextureCookCancel, PreemptsEncodeInProgress)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    // BC7, the costliest format per block, and sized so the encode dwarfs the
    // source decode and runs long enough to discriminate (65536 blocks, 128 bands
    // of kTextureCookBandBlocks), so the cancel below lands inside the encode
    // rather than ahead of it — which is what makes this a test of the BAND poll
    // and not of the per-level one.
    const std::vector<uint8> tga = GradientTga(1024);
    const TextureCookInputs in = MakeInputs(TextureCookUsage::Color, TextureColorSpace::Linear,
                                            /*mips=*/false);

    const auto timedCook = [&](const std::shared_ptr<std::atomic<bool>>& cancel, bool& okOut,
                               std::string& errorOut) {
        std::vector<uint8> cooked;
        const auto start = std::chrono::steady_clock::now();
        okOut = CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", in, TextureCookOutput::BC7, cooked,
                            errorOut, [cancel]() { return cancel && cancel->load(); });
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        if (!okOut)
        {
            EXPECT_TRUE(cooked.empty());
        }
        return ms;
    };

    bool controlOk = false;
    std::string controlError;
    const double controlMs = timedCook(std::make_shared<std::atomic<bool>>(false), controlOk,
                                       controlError);
    ASSERT_TRUE(controlOk) << controlError;
    // Instrument check: with a control this short there is no room to tell
    // "stopped at a band" from "ran to the end", so a pass would mean nothing.
    // A fast config (Release, or a faster machine) is not a defect in the
    // cook, so skip rather than fail — the reading, not the code, is what the
    // configuration invalidated.
    if (controlMs <= 40.0)
        GTEST_SKIP() << "uncancelled control too short to discriminate: " << controlMs << "ms";

    // Cancel an eighth of the way in: comfortably after the pre-encode poll,
    // comfortably before the level would finish. Spin to the deadline instead of
    // sleeping — sleep_for's granularity overruns a sub-100ms target.
    const double delayMs = controlMs / 8.0;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::thread canceller([cancel, delayMs] {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                  std::chrono::duration<double, std::milli>(delayMs));
        while (std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        cancel->store(true, std::memory_order_release);
    });

    bool ok = true;
    std::string error;
    const double cancelledMs = timedCook(cancel, ok, error);
    canceller.join();

    // With one level there are exactly two polls outside the band loop — before
    // the decode and at the top of the level loop — and both run within a few ms
    // of the start, far ahead of the cancel. So a cancelled result here can only
    // have come from a band poll; the timings below corroborate that and pin the
    // latency, but the discrimination does not rest on them.
    EXPECT_FALSE(ok);
    EXPECT_EQ(error, std::string(kTextureCookCancelledError));
    // Ran until the cancel, so it was preempted mid-encode rather than at one of
    // those two early polls...
    EXPECT_GE(cancelledMs, delayMs * 0.9);
    // ...and stopped a band in, not a level in. Measured 2026-10-14 (DebugFast,
    // Ryzen 9 9950X3D): 20ms against a 149ms control, i.e. 13%; with the band poll
    // deleted the cook runs the control's full duration and returns true.
    EXPECT_LT(cancelledMs, controlMs * 0.7)
        << "cancel did not preempt the level: " << cancelledMs << "ms vs " << controlMs
        << "ms uncancelled";
    RecordProperty("controlMs", static_cast<int>(controlMs));
    RecordProperty("cancelledMs", static_cast<int>(cancelledMs));
}

// ── One texture's bands spread across workers ────────────────────────────────
//
// TextureCookWorkers hands a level's bands to pool workers; every band writes its
// own slice of the payload, so the bytes must be the one-thread encode's exactly —
// the same cache key has to name the same bytes whichever way it was cooked. The
// pools here have more workers than the decode gate's texture share, as the
// editor's do.

struct SpreadPool
{
    static constexpr size_t kPoolWorkers = 8; // a gate of six slots, four for texture work

    // Gate slots given back, each by a helper: the cooking thread here is the
    // test's own and takes none. Zero means the encode never left that thread.
    std::atomic<uint32> HelperSlotsReleased{0};
    JobSystem::WorkStealingThreadPool Pool{kPoolWorkers};
    TextureCookWorkers Workers{Pool, std::make_shared<AssetDecodeGate>(kPoolWorkers, 0,
                                                                       [this] { HelperSlotsReleased.fetch_add(1); })};
};

// Every level of a full chain, odd extents included (a partial right block column,
// a partial bottom block row, a last band shorter than the rest), at the maximum
// split (one block row per band) and at the cook's default granularity.
TEST(TextureCookParallel, SpreadEncodeMatchesOneThread)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    struct SpreadCase
    {
        TextureCookOutput Output;
        uint32 Width;
        uint32 Height;
        bool IsFloat;
    };
    const SpreadCase cases[] = {
        // 33 blocks per row: the default band is 15 block rows, so 126 px (32 block
        // rows) splits into 15 + 15 + 2.
        {TextureCookOutput::BC1, 130, 126, false},
        {TextureCookOutput::BC4, 130, 126, false},
        {TextureCookOutput::BC5, 66, 62, false},
        {TextureCookOutput::BC7, 66, 62, false},
        {TextureCookOutput::BC7, 258, 98, false},
        {TextureCookOutput::BC6H, 34, 30, true},
    };
    constexpr uint32 kWholeLevelBand = 1u << 24;

    SpreadPool spread;
    for (const auto& c : cases)
    {
        const uint32 levels = ComputeTextureCookMipCount(c.Width, c.Height, TextureCookSettings{});
        uint32 w = c.Width, h = c.Height;
        for (uint32 level = 0; level < levels; ++level)
        {
            const TextureCookMipLevel src = MakeLevel(w, h, c.IsFloat);
            const std::string where = "output " + std::to_string(static_cast<int>(c.Output)) + " level " +
                                      std::to_string(level) + " (" + std::to_string(w) + "x" + std::to_string(h) + ")";

            std::vector<uint8> oneThread, maxSplit, defaultSplit;
            std::string error;
            ASSERT_TRUE(CompressTextureCookLevel(src, c.IsFloat, c.Output, kWholeLevelBand, oneThread, error))
                << where << ": " << error;
            ASSERT_TRUE(CompressTextureCookLevel(src, c.IsFloat, c.Output, /*bandBlocks=*/1, maxSplit, error, {},
                                                 &spread.Workers))
                << where << ": " << error;
            ASSERT_TRUE(CompressTextureCookLevel(src, c.IsFloat, c.Output, /*bandBlocks=*/0, defaultSplit, error, {},
                                                 &spread.Workers))
                << where << ": " << error;

            ASSERT_FALSE(oneThread.empty()) << where;
            EXPECT_EQ(maxSplit, oneThread) << where << ": one-block-row bands across workers differ";
            EXPECT_EQ(defaultSplit, oneThread) << where << ": default bands across workers differ";

            w = std::max(w / 2u, 1u);
            h = std::max(h / 2u, 1u);
        }
    }
    EXPECT_GT(spread.HelperSlotsReleased.load(), 0u)
        << "no helper took a gate slot: the encode never left the calling thread";
}

// Opaque gradient with a cut-out lattice: BC7 encodes the transparent blocks
// through the endpoint repair, which a spread encode runs per band too.
std::vector<uint8> CutoutRgba(uint32 width, uint32 height)
{
    std::vector<uint8> rgba(static_cast<size_t>(width) * height * 4);
    for (uint32 y = 0; y < height; ++y)
    {
        for (uint32 x = 0; x < width; ++x)
        {
            uint8* px = rgba.data() + (static_cast<size_t>(y) * width + x) * 4;
            px[0] = static_cast<uint8>((x * 255) / (width - 1));
            px[1] = static_cast<uint8>((y * 255) / (height - 1));
            px[2] = static_cast<uint8>((x * 7 + y * 13) & 0xFF);
            px[3] = ((x / 3 + y / 5) % 4 == 0) ? 0 : 255;
        }
    }
    return rgba;
}

std::vector<uint8> CutoutTga(uint32 width, uint32 height)
{
    return MakeTga(width, height, CutoutRgba(width, height));
}

// No spread cook promises that a helper joins: the calling thread can encode every
// band before a worker starts one. The spread cooks repeat until a helper gives back
// a slot; the limit makes a pool that never runs a helper a failure, not a hang.
constexpr int kMaxSpreadCookRoundsForAHelper = 64;

// The whole cook (decode, mips, every level, the KTX2 container) spread across
// workers is the one-thread cook byte for byte, so it keys and caches the same.
TEST(TextureCookParallel, SpreadCookMatchesOneThreadCook)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    const std::vector<uint8> tga = CutoutTga(136, 78);
    const std::vector<uint8> hdr = MakeHdr(70, 46, 2.5f, 0.75f, 0.25f);
    struct CookCase
    {
        const std::vector<uint8>& Source;
        const char* Name;
        const char* Extension;
        TextureCookInputs Inputs;
        TextureCookOutput Output;
        std::vector<uint8> OneThread;
    };
    CookCase cases[] = {
        {tga, "fixture.tga", ".tga", MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB), TextureCookOutput::BC7},
        {tga, "fixture.tga", ".tga", MakeInputs(TextureCookUsage::Normal, TextureColorSpace::Linear), TextureCookOutput::BC5},
        {tga, "fixture.tga", ".tga", MakeInputs(TextureCookUsage::Mask, TextureColorSpace::Linear), TextureCookOutput::BC4},
        {hdr, "fixture.hdr", ".hdr", MakeInputs(TextureCookUsage::Color, TextureColorSpace::Linear), TextureCookOutput::BC6H},
    };
    for (CookCase& c : cases)
    {
        SCOPED_TRACE("output " + std::to_string(static_cast<int>(c.Output)));
        std::string error;
        ASSERT_TRUE(CookTexture(c.Source.data(), c.Source.size(), c.Name, c.Extension, c.Inputs, c.Output, c.OneThread,
                                error))
            << error;
        ASSERT_FALSE(c.OneThread.empty());
    }

    SpreadPool spread;
    for (int round = 0; round < kMaxSpreadCookRoundsForAHelper && spread.HelperSlotsReleased.load() == 0; ++round)
    {
        for (const CookCase& c : cases)
        {
            SCOPED_TRACE("round " + std::to_string(round) + ", output " + std::to_string(static_cast<int>(c.Output)));
            std::vector<uint8> spreadCook;
            std::string error;
            ASSERT_TRUE(CookTexture(c.Source.data(), c.Source.size(), c.Name, c.Extension, c.Inputs, c.Output,
                                    spreadCook, error, {}, &spread.Workers))
                << error;
            ASSERT_EQ(spreadCook, c.OneThread);
        }
    }
    EXPECT_GT(spread.HelperSlotsReleased.load(), 0u)
        << "no helper gave back a gate slot in " << kMaxSpreadCookRoundsForAHelper
        << " rounds of the spread cooks: the encode never left the calling thread";
}

// A cancel on the cooking thread's third poll. Each helper waits in the gate's release
// callback after its band until the cancel is sent, so bands are left at the third
// poll however the threads are scheduled.
struct CancelOnThirdPoll
{
    static constexpr int kPollsBeforeCancel = 3;
    int Polls = 0; // only the cooking thread polls
    std::mutex Mutex;
    std::condition_variable Sent;
    bool Cancelled = false;

    bool Poll()
    {
        if (++Polls < kPollsBeforeCancel)
            return false;
        {
            const std::lock_guard<std::mutex> lock(Mutex);
            Cancelled = true;
        }
        Sent.notify_all();
        return true;
    }

    // The bound makes a cancel that is never sent a failure, not a hang.
    void HoldHelper()
    {
        std::unique_lock<std::mutex> lock(Mutex);
        Sent.wait_for(lock, std::chrono::seconds(10), [this] { return Cancelled; });
    }
};

// A cancel seen by the cooking thread mid-level ends the spread encode with the
// cancel error and no bytes, after the bands already started have finished.
TEST(TextureCookParallel, CancelStopsSpreadEncode)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";

    const TextureCookMipLevel src = MakeLevel(256, 256, /*isFloat=*/false);
    CancelOnThirdPoll cancel;
    JobSystem::WorkStealingThreadPool pool{SpreadPool::kPoolWorkers};
    TextureCookWorkers workers{pool, std::make_shared<AssetDecodeGate>(SpreadPool::kPoolWorkers, 0,
                                                                       [&cancel] { cancel.HoldHelper(); })};
    std::vector<uint8> payload;
    std::string error;
    EXPECT_FALSE(CompressTextureCookLevel(src, /*isFloat=*/false, TextureCookOutput::BC7, /*bandBlocks=*/1, payload,
                                          error, [&cancel] { return cancel.Poll(); }, &workers));
    EXPECT_EQ(error, std::string(kTextureCookCancelledError));
    EXPECT_TRUE(payload.empty());
    EXPECT_EQ(cancel.Polls, CancelOnThirdPoll::kPollsBeforeCancel)
        << "the encode must stop polling once it has been cancelled";
}

// ── Memory ───────────────────────────────────────────────────────────────────

// A Radiance file whose texels ramp across both axes (one RGBE texel each, no RLE).
std::vector<uint8> GradientHdr(uint32 size)
{
    const std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " + std::to_string(size) + " +X " +
                               std::to_string(size) + "\n";
    std::vector<uint8> hdr(header.begin(), header.end());
    for (uint32 y = 0; y < size; ++y)
        for (uint32 x = 0; x < size; ++x)
        {
            // Mantissas 64..255 under exponents 2^-1..2^2: radiance 0.125 to 4.
            const uint8 texel[4] = {static_cast<uint8>(64 + (x * 191) / (size - 1)),
                                    static_cast<uint8>(64 + (y * 191) / (size - 1)), 128,
                                    static_cast<uint8>(128 + ((x + y) * 4) / (2 * size))};
            hdr.insert(hdr.end(), texel, texel + 4);
        }
    return hdr;
}

std::vector<uint8> ReadFixture(const char* name)
{
    const std::filesystem::path path = TestPaths::StagedRoot() / "Engine/Tests/Fixtures" / name;
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// One cook miss of a 256x256 source, and the most heap allocations a steady one takes: the
// decoder's pixels, the arena's block and its block list, and the file. An uncompressed chain
// is built in the file, so it takes no arena.
struct SteadyCook
{
    const char* Name;
    std::vector<uint8> Source;
    const char* Extension;
    TextureCookInputs Inputs;
    TextureCookOutput Output;
    uint64 MaxAllocations;
};

// The BC7 and uncompressed outputs only: the other formats encode through DirectXTex, which
// allocates its own output for each band.
std::vector<SteadyCook> SteadyCooks()
{
    const std::vector<uint8> albedo = ReadFixture("bc7_albedo_256.png");
    TextureCookInputs coverage = MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB);
    coverage.Settings.PreserveAlphaCoverage = true;
    return {
        {"albedo BC7", albedo, ".png", MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB),
         TextureCookOutput::BC7, 4},
        {"cutout BC7 with alpha coverage", ReadFixture("bc7_cutout_256.png"), ".png", coverage,
         TextureCookOutput::BC7, 4},
        {"albedo uncompressed", albedo, ".png", MakeInputs(TextureCookUsage::Auto, TextureColorSpace::SRGB),
         TextureCookOutput::Uncompressed, 2},
        {"radiance uncompressed", GradientHdr(256), ".hdr",
         MakeInputs(TextureCookUsage::Auto, TextureColorSpace::Linear), TextureCookOutput::Uncompressed, 2},
    };
}

// A cook miss keeps its levels in one arena, gathers each BC7 band in scratch and writes each payload
// once, into the file. The first cook makes the encoder's tables and this thread's scratch. An image
// without the allocation hook (a Windows Release Engine.dll) counts nothing, so the check is "at most".
TEST(TextureCookMemory, ASteadyCookMissAllocatesOnlyTheDecodeTheArenaAndTheFile)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    for (const SteadyCook& c : SteadyCooks())
    {
        ASSERT_FALSE(c.Source.empty()) << c.Name << ": fixture not staged";
        std::vector<uint8> first, steady;
        std::string error;
        ASSERT_TRUE(CookTexture(c.Source.data(), c.Source.size(), c.Name, c.Extension, c.Inputs, c.Output, first,
                                error))
            << c.Name << ": " << error;
        uint64 allocations = 0;
        {
            Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            ASSERT_TRUE(CookTexture(c.Source.data(), c.Source.size(), c.Name, c.Extension, c.Inputs, c.Output,
                                    steady, error))
                << c.Name << ": " << error;
            allocations = scope.Count();
        }
        EXPECT_LE(allocations, c.MaxAllocations) << c.Name;
        EXPECT_EQ(steady, first) << c.Name;
    }
}

// The file libktx's own writer makes from the levels that the public mip and encode steps give:
// the cook writes each payload in place, and its file must equal this one byte for byte.
std::vector<uint8> LibktxWrittenFile(const std::vector<uint8>& rgba, uint32 width, uint32 height,
                                     const TextureCookInputs& in, TextureCookOutput output, uint32 vkFormat)
{
    std::vector<TextureCookMipLevel> chain{{rgba, width, height}};
    EXPECT_TRUE(BuildTextureCookMipChain(chain, ComputeTextureCookMipCount(width, height, in.Settings), false,
                                         in.ColorSpace == TextureColorSpace::SRGB, in.Settings));
    ktxTextureCreateInfo createInfo{};
    createInfo.vkFormat = vkFormat;
    createInfo.baseWidth = width;
    createInfo.baseHeight = height;
    createInfo.baseDepth = 1;
    createInfo.numDimensions = 2;
    createInfo.numLevels = static_cast<ktx_uint32_t>(chain.size());
    createInfo.numLayers = 1;
    createInfo.numFaces = 1;
    ktxTexture2* texture = nullptr;
    EXPECT_EQ(ktxTexture2_Create(&createInfo, KTX_TEXTURE_CREATE_ALLOC_STORAGE, &texture), KTX_SUCCESS);
    if (!texture)
        return {};
    for (uint32 level = 0; level < chain.size(); ++level)
    {
        std::vector<uint8> payload = chain[level].Bytes;
        std::string error;
        if (output != TextureCookOutput::Uncompressed)
        {
            EXPECT_TRUE(CompressTextureCookLevel(chain[level], false, output, 0, payload, error, {}, nullptr,
                                                 in.Settings.PreserveAlphaCoverage))
                << error;
        }
        EXPECT_EQ(ktxTexture_SetImageFromMemory(ktxTexture(texture), level, 0, 0, payload.data(), payload.size()),
                  KTX_SUCCESS);
    }
    const char* writer = "GameEngine.TextureCook v1";
    ktxHashList_AddKVPair(&texture->kvDataHead, KTX_WRITER_KEY, static_cast<ktx_uint32_t>(std::strlen(writer) + 1),
                          writer);
    ktx_uint8_t* bytes = nullptr;
    ktx_size_t size = 0;
    EXPECT_EQ(ktxTexture_WriteToMemory(ktxTexture(texture), &bytes, &size), KTX_SUCCESS);
    ktxTexture_Destroy(ktxTexture(texture));
    std::vector<uint8> file(bytes, bytes + size);
    std::free(bytes);
    return file;
}

TEST(TextureCookDeterminism, TheCookWritesTheFileLibktxWritesFromTheSameLevels)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    // Odd extents, so the tail levels hold partial blocks.
    constexpr uint32 kWidth = 70;
    constexpr uint32 kHeight = 38;
    const std::vector<uint8> rgba = CutoutRgba(kWidth, kHeight);
    const std::vector<uint8> tga = MakeTga(kWidth, kHeight, rgba);
    TextureCookInputs coverage = MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB);
    coverage.Settings.PreserveAlphaCoverage = true;
    struct Case
    {
        const char* Name;
        TextureCookInputs Inputs;
        TextureCookOutput Output;
        uint32 VkFormat;
    };
    const Case cases[] = {
        {"BC7", MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB), TextureCookOutput::BC7,
         VK_FORMAT_BC7_SRGB_BLOCK},
        {"BC7 with alpha coverage", coverage, TextureCookOutput::BC7, VK_FORMAT_BC7_SRGB_BLOCK},
        {"BC1", MakeInputs(TextureCookUsage::Color, TextureColorSpace::SRGB), TextureCookOutput::BC1,
         VK_FORMAT_BC1_RGB_SRGB_BLOCK},
        {"BC4", MakeInputs(TextureCookUsage::Mask, TextureColorSpace::Linear), TextureCookOutput::BC4,
         VK_FORMAT_BC4_UNORM_BLOCK},
        {"BC5", MakeInputs(TextureCookUsage::Normal, TextureColorSpace::Linear), TextureCookOutput::BC5,
         VK_FORMAT_BC5_UNORM_BLOCK},
        {"uncompressed", MakeInputs(TextureCookUsage::Auto, TextureColorSpace::SRGB),
         TextureCookOutput::Uncompressed, VK_FORMAT_R8G8B8A8_SRGB},
    };
    for (const Case& c : cases)
    {
        std::vector<uint8> cooked;
        std::string error;
        ASSERT_TRUE(CookTexture(tga.data(), tga.size(), "fixture.tga", ".tga", c.Inputs, c.Output, cooked, error))
            << c.Name << ": " << error;
        EXPECT_EQ(cooked, LibktxWrittenFile(rgba, kWidth, kHeight, c.Inputs, c.Output, c.VkFormat)) << c.Name;
    }
}

// ── Recorded BC7 bytes ───────────────────────────────────────────────────────
// The cook's BC7 payloads as FNV-1a 64 hashes, recorded with bc7e on avx512. The sets give different
// bytes for a small share of blocks, so the hashes hold on avx512 only.
inline constexpr std::string_view kRecordedInstructionSet = "avx512";

// A gradient level as MakeLevel builds it, and every level of its chain below, encoded in order.
std::vector<uint8> EncodeBC7Chain(uint32 width, uint32 height, bool isFloat)
{
    std::vector<uint8> chain;
    TextureCookSettings fullChain;
    const uint32 levels = ComputeTextureCookMipCount(width, height, fullChain);
    for (uint32 level = 0; level < levels; ++level)
    {
        std::vector<uint8> payload;
        std::string error;
        EXPECT_TRUE(CompressTextureCookLevel(MakeLevel(width, height, isFloat), isFloat, TextureCookOutput::BC7, 0,
                                             payload, error))
            << error;
        chain.insert(chain.end(), payload.begin(), payload.end());
        width = std::max(width / 2u, 1u);
        height = std::max(height / 2u, 1u);
    }
    return chain;
}

// Seeded noise in every channel; a quarter of the texels are transparent under odd RGB, the case
// whose endpoint p-bit the repair clears.
TextureCookMipLevel NoiseWithTransparentOddTexels(uint32 width, uint32 height)
{
    TextureCookMipLevel level;
    level.Width = width;
    level.Height = height;
    level.Bytes.resize(static_cast<size_t>(width) * height * 4);
    uint32 state = 0x2545F491u;
    for (size_t texel = 0; texel < static_cast<size_t>(width) * height; ++texel)
    {
        uint8* px = level.Bytes.data() + texel * 4;
        for (uint32 c = 0; c < 4; ++c)
        {
            state = state * 1664525u + 1013904223u;
            px[c] = static_cast<uint8>(state >> 24);
        }
        if (px[3] < 64)
        {
            px[0] |= 1u;
            px[1] |= 1u;
            px[2] |= 1u;
            px[3] = 0;
        }
    }
    return level;
}

// The levels of TextureCookBc.Bc7PartialBlocksEncodeAsEdgeReplicatedBlocks, encoded in order.
std::vector<uint8> EncodeBC7PartialLevels()
{
    std::vector<uint8> all;
    for (const auto& [width, height] : kPartialBlockExtents)
    {
        std::vector<uint8> payload;
        std::string error;
        EXPECT_TRUE(CompressTextureCookLevel(PartialBlockLevel(width, height), false, TextureCookOutput::BC7, 0, payload,
                                             error))
            << error;
        all.insert(all.end(), payload.begin(), payload.end());
    }
    return all;
}

std::vector<uint8> EncodeBC7Level(const TextureCookMipLevel& level, bool keepsAlpha = false)
{
    std::vector<uint8> payload;
    std::string error;
    EXPECT_TRUE(CompressTextureCookLevel(level, false, TextureCookOutput::BC7, 0, payload, error, {}, nullptr,
                                         keepsAlpha))
        << error;
    return payload;
}

// The cutout's chain with its alpha coverage kept: the coverage search encodes, repairs and
// decodes its levels of one block.
std::vector<uint8> CoverageChainOfTheCutout()
{
    TextureCookSettings settings;
    settings.PreserveAlphaCoverage = true;
    settings.AlphaCoverageCutoff = 0.5f;
    const TextureCookMipLevel base = LoadFixtureLevel("bc7_cutout_256.png");
    std::vector<TextureCookMipLevel> chain{base};
    EXPECT_TRUE(BuildTextureCookMipChain(chain, ComputeTextureCookMipCount(base.Width, base.Height, settings), false,
                                         true, settings));
    std::vector<uint8> all;
    for (const TextureCookMipLevel& level : chain)
        all.insert(all.end(), level.Bytes.begin(), level.Bytes.end());
    return all;
}

uint64 HashBytes(const std::vector<uint8>& bytes)
{
    return Hashing::Fnv1a64(bytes.data(), bytes.size());
}

TEST(TextureCookDeterminism, Bc7PayloadsMatchTheRecordedBytes)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    if (BlockCompression::BC7EncoderInstructionSet() != kRecordedInstructionSet)
        GTEST_SKIP() << "the bytes were recorded with bc7e on " << kRecordedInstructionSet << ", this host runs "
                     << BlockCompression::BC7EncoderInstructionSet();
    struct RecordedCase
    {
        const char* Name;
        std::vector<uint8> Bytes;
        uint64 Hash;
    };
    const TextureCookMipLevel oneNoiseBlock = NoiseWithTransparentOddTexels(4, 4);
    const RecordedCase cases[] = {
        {"gradient chain 66 x 62", EncodeBC7Chain(66, 62, false), 0xcaaf0b5f20481a17ull},
        {"float gradient chain 34 x 30", EncodeBC7Chain(34, 30, true), 0x3bc54dc49473586cull},
        {"partial blocks 6 x 5, 2 x 2, 1 x 1", EncodeBC7PartialLevels(), 0x3fc2542e2973197aull},
        {"transparent white blocks", EncodeBC7Level(TransparentWhiteBlocks()), 0x816b78ae7d073d56ull},
        {"noise with transparent odd texels", EncodeBC7Level(NoiseWithTransparentOddTexels(64, 64)), 0xd8e3a7c2eb53515eull},
        {"one block that keeps its alpha", EncodeBC7Level(oneNoiseBlock, true), 0x50238fd4e034dd5dull},
        {"albedo fixture", EncodeBC7Level(LoadFixtureLevel("bc7_albedo_256.png")), 0x63e56b011d3b6566ull},
        {"cutout fixture", EncodeBC7Level(LoadFixtureLevel("bc7_cutout_256.png")), 0xf2133e38716c5f8aull},
        {"coverage chain of the cutout", CoverageChainOfTheCutout(), 0xb6f4b67c6fd83860ull},
    };
    for (const RecordedCase& c : cases)
    {
        ASSERT_FALSE(c.Bytes.empty()) << c.Name;
        EXPECT_EQ(HashBytes(c.Bytes), c.Hash) << c.Name;
    }
}

#endif // GE_HAVE_KTX

} // namespace
