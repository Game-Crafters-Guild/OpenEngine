#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/TextureCook.h"
#include "EngineLogCapture.h"
#include "TextureAlphaCoverageOracle.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{
TextureCookMipLevel CoveragePattern(uint32 width, uint32 height)
{
    TextureCookMipLevel image;
    image.Width = width;
    image.Height = height;
    image.Bytes.resize(static_cast<size_t>(width) * height * 4);
    constexpr uint8 alpha[] = {0, 0, 17, 63, 127, 128, 190, 255, 255, 255, 1};
    for (size_t i = 0; i < image.Bytes.size() / 4; ++i)
    {
        image.Bytes[i * 4] = static_cast<uint8>(i * 37);
        image.Bytes[i * 4 + 1] = static_cast<uint8>(i * 19 + 41);
        image.Bytes[i * 4 + 2] = static_cast<uint8>(i * 73 + 13);
        image.Bytes[i * 4 + 3] = alpha[(i * 7 + i / width) % std::size(alpha)];
    }
    return image;
}

std::vector<uint8> CoverageTga(const TextureCookMipLevel& image)
{
    std::vector<uint8> bytes(18, 0);
    bytes[2] = 2;
    bytes[12] = static_cast<uint8>(image.Width);
    bytes[13] = static_cast<uint8>(image.Width >> 8);
    bytes[14] = static_cast<uint8>(image.Height);
    bytes[15] = static_cast<uint8>(image.Height >> 8);
    bytes[16] = 32;
    bytes[17] = 0x28;
    for (size_t i = 0; i < image.Bytes.size(); i += 4)
        bytes.insert(bytes.end(), {image.Bytes[i + 2], image.Bytes[i + 1], image.Bytes[i], image.Bytes[i + 3]});
    return bytes;
}

// A sparse leaf atlas: in each 32 x 32 cell one leaf, 18 by 9 texels at alpha 255, on alpha 0.
TextureCookMipLevel SparseLeafPattern()
{
    constexpr uint32 kSize = 256, kCell = 32;
    TextureCookMipLevel image;
    image.Width = kSize;
    image.Height = kSize;
    image.Bytes.reserve(static_cast<size_t>(kSize) * kSize * 4);
    for (uint32 y = 0; y < kSize; ++y)
        for (uint32 x = 0; x < kSize; ++x)
        {
            const float dx = (float(x % kCell) - kCell / 2) / 9.0f, dy = (float(y % kCell) - kCell / 2) / 4.5f;
            image.Bytes.insert(image.Bytes.end(), {uint8(40), uint8(120), uint8(60),
                                                   uint8(dx * dx + dy * dy <= 1.0f ? 255 : 0)});
        }
    return image;
}
} // namespace

TEST(TextureAlphaCoverage, MetadataIsStrictTransactionalAndDisabledCutoffIsInert)
{
    TextureCookSettings settings;
    settings.PreserveAlphaCoverage = true;
    settings.AlphaCoverageCutoff = 0.7f;
    std::string error;
    for (const std::string enable : {"true", "yes", " 1", "2"})
    {
        EXPECT_FALSE(ParseTextureAlphaCoverageMeta(enable, ".5", settings, error));
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(settings.PreserveAlphaCoverage);
        EXPECT_FLOAT_EQ(settings.AlphaCoverageCutoff, 0.7f);
    }
    for (const std::string value : {"nan", "inf", "-0.1", "1.1", "0.5junk", "0,5", " 0.5", "+0.5", "0x1p-1", "0.5 ", "1e-999"})
    {
        EXPECT_FALSE(ParseTextureAlphaCoverageMeta("1", value, settings, error));
        EXPECT_FLOAT_EQ(settings.AlphaCoverageCutoff, 0.7f);
    }
    for (const float cutoff : {0.0f, -0.0f, 0.5f, 0.538f, std::nextafter(0.5f, 1.0f), 1.0f, std::numeric_limits<float>::denorm_min()})
    {
        ASSERT_TRUE(ParseTextureAlphaCoverageMeta("1", TextureAlphaCutoffMetaValue(cutoff), settings, error));
        EXPECT_EQ(settings.AlphaCoverageCutoff, cutoff);
        if (cutoff == 0.0f)
        {
            EXPECT_FALSE(std::signbit(settings.AlphaCoverageCutoff));
        }
    }
    ASSERT_TRUE(ParseTextureAlphaCoverageMeta("0", "nan", settings, error));
    EXPECT_FALSE(settings.PreserveAlphaCoverage);
    ASSERT_TRUE(ParseTextureAlphaCoverageMeta("1", "", settings, error));
    EXPECT_EQ(settings.AlphaCoverageCutoff, 0.5f);
}

TEST(TextureAlphaCoverage, RequestedAlphaLossAndInvalidActiveInputsAreRejected)
{
    TextureCookSettings settings;
    settings.PreserveAlphaCoverage = true;
    std::string error;
    for (const auto format : {TextureCookCompression::BC1, TextureCookCompression::BC4,
                              TextureCookCompression::BC5, TextureCookCompression::BC6H})
    {
        settings.Compression = format;
        EXPECT_FALSE(ValidateTextureAlphaCoverageSettings(settings, false, error));
        // A no-BC device's RGBA fallback must not erase requested-format admission.
        EXPECT_EQ(ResolveTextureCookOutput(settings, false, false, true), TextureCookOutput::Uncompressed);
    }
    settings.Compression = TextureCookCompression::Auto;
    settings.Usage = TextureCookUsage::Mask;
    EXPECT_FALSE(ValidateTextureAlphaCoverageSettings(settings, false, error));
    settings.Compression = TextureCookCompression::None;
    settings.Usage = TextureCookUsage::Normal;
    EXPECT_FALSE(ValidateTextureAlphaCoverageSettings(settings, false, error));
    settings.Usage = TextureCookUsage::Color;
    EXPECT_FALSE(ValidateTextureAlphaCoverageSettings(settings, true, error));
    for (float bad : {-1.0f, 2.0f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()})
    {
        settings.AlphaCoverageCutoff = bad;
        EXPECT_FALSE(ValidateTextureAlphaCoverageSettings(settings, false, error));
    }
    settings.PreserveAlphaCoverage = false;
    EXPECT_TRUE(ValidateTextureAlphaCoverageSettings(settings, true, error));
}

namespace
{
using MetadataList = std::vector<std::pair<std::string, std::string>>;

// MaskedTextureCoverageCutoff over `metadata`, read the way ResolveTextureCookInputs reads it.
std::optional<float> MaskDefault(const std::string& extension, const MetadataList& metadata, float materialCutoff)
{
    return MaskedTextureCoverageCutoff(
        extension,
        [&metadata](const char* key, std::string& value) {
            const auto found = std::find_if(metadata.begin(), metadata.end(),
                                            [key](const auto& entry) { return entry.first == key; });
            if (found == metadata.end())
                return false;
            value = found->second;
            return true;
        },
        materialCutoff);
}

// A color texture's metadata after an albedo bind, with `key` set to `value`.
MetadataList ColorTextureWith(const char* key, const char* value)
{
    return {{kTextureUsageMetaKey, "color"}, {key, value}};
}

const MetadataList kColorTexture = {{kTextureUsageMetaKey, "color"}};
} // namespace

// The surfaces multiply the albedo slots' alpha into the opacity a Mask material cuts; no other
// known slot carries opacity.
TEST(TextureAlphaCoverage, OnlyTheAlbedoSlotsCarryOpacity)
{
    for (const char* slot : {"albedoMap", "triplanarAlbedoTop", "triplanarAlbedoSide", "triplanarAlbedoBottom"})
        EXPECT_TRUE(IsOpacityTextureSlot(HashStringId(slot))) << slot;
    for (const char* slot : {"emissiveMap", "normalMap", "aoMap", "metallicRoughnessMap", "heightMap", "customMask"})
        EXPECT_FALSE(IsOpacityTextureSlot(HashStringId(slot))) << slot;
}

// A cut-out texture with no coverage choice (leaves, a fence, chain link, hair cards) takes the
// material's cutoff, clamped to [0, 1] as the alpha test clamps it.
TEST(TextureAlphaCoverage, AMaskDefaultTakesTheMaterialCutoffForATextureWithNoChoice)
{
    for (const char* extension : {".png", ".tga", ".jpg", ".psd"})
        EXPECT_EQ(MaskDefault(extension, kColorTexture, 0.5f), 0.5f) << extension;
    EXPECT_EQ(MaskDefault(".png", kColorTexture, 0.33f), 0.33f);
    EXPECT_EQ(MaskDefault(".png", kColorTexture, 1.5f), 1.0f);
    EXPECT_EQ(MaskDefault(".png", {}, 0.5f), 0.5f) << "a texture no slot has classified yet";
    EXPECT_EQ(MaskDefault(".png", ColorTextureWith(kTextureAlphaCoverageMetaKey, ""), 0.5f), 0.5f)
        << "an empty value is no choice";
    for (const char* compression : {"auto", "none", "bc7"})
        EXPECT_EQ(MaskDefault(".png", ColorTextureWith(kTextureCompressionMetaKey, compression), 0.5f), 0.5f)
            << compression;
}

// The default never overrides a stored choice and never enables a policy the cook would refuse,
// so no texture that loads today is refused after a Mask material binds it.
TEST(TextureAlphaCoverage, AMaskDefaultKeepsAStoredChoiceAndNeverEnablesARefusedPolicy)
{
    for (const char* choice : {"0", "1"})
        EXPECT_FALSE(MaskDefault(".png", ColorTextureWith(kTextureAlphaCoverageMetaKey, choice), 0.5f).has_value())
            << choice;
    for (const char* extension : {".hdr", ".ktx", ".ktx2", ".svg"})
        EXPECT_FALSE(MaskDefault(extension, kColorTexture, 0.5f).has_value()) << extension;
    for (const char* compression : {"bc1", "bc4", "bc5", "bc6h"})
        EXPECT_FALSE(MaskDefault(".png", ColorTextureWith(kTextureCompressionMetaKey, compression), 0.5f).has_value())
            << compression;
    EXPECT_FALSE(MaskDefault(".png", {{kTextureUsageMetaKey, "normal"}}, 0.5f).has_value());
    EXPECT_FALSE(MaskDefault(".png", {{kTextureUsageMetaKey, "mask"}}, 0.5f).has_value());
    EXPECT_FALSE(MaskDefault(".png", {{kTextureAlphaCoverageMetaKey, "yes"}}, 0.5f).has_value())
        << "an invalid stored choice stays for the cook to report";
    for (const float cutoff : {0.0f, -0.25f, std::numeric_limits<float>::quiet_NaN()})
        EXPECT_FALSE(MaskDefault(".png", kColorTexture, cutoff).has_value()) << cutoff;
}

// A stored default takes the lowest cutoff of the Mask materials that bind it, in any order.
TEST(TextureAlphaCoverage, AStoredDefaultMovesOnlyToALowerMaterialCutoff)
{
    const MetadataList storedDefault = {{kTextureUsageMetaKey, "color"},
                                        {kTextureAlphaCoverageMetaKey, kTextureAlphaCoverageDefault},
                                        {kTextureAlphaCutoffMetaKey, "0.5"}};
    EXPECT_EQ(MaskDefault(".png", storedDefault, 0.4f), 0.4f);
    EXPECT_FALSE(MaskDefault(".png", storedDefault, 0.5f).has_value());
    EXPECT_FALSE(MaskDefault(".png", storedDefault, 0.6f).has_value());
}

// The default never refuses a texture: settings it cannot use turn it off. A person's "1" with
// the same settings still fails, so the inspector can name the fix.
TEST(TextureAlphaCoverage, AnUnusableDefaultTurnsOffWhereAPersonsChoiceFails)
{
    TextureCookSettings settings;
    settings.Compression = TextureCookCompression::BC1;
    std::string error;
    EXPECT_TRUE(ResolveTextureAlphaCoverage(kTextureAlphaCoverageDefault, "0.5", false, settings, error)) << error;
    EXPECT_FALSE(settings.PreserveAlphaCoverage);
    EXPECT_FALSE(ResolveTextureAlphaCoverage("1", "0.5", false, settings, error));
    settings.Compression = TextureCookCompression::BC7;
    EXPECT_TRUE(ResolveTextureAlphaCoverage(kTextureAlphaCoverageDefault, "0.4", false, settings, error)) << error;
    EXPECT_TRUE(settings.PreserveAlphaCoverage);
    EXPECT_EQ(settings.AlphaCoverageCutoff, 0.4f);
}

#if defined(GE_HAVE_KTX)
// Follow the existing cook suite's feature boundary for source-image/roundtrip
// tests; metadata admission above remains available in minimal builds.
namespace
{
// `level` with every alpha byte scaled by `scale` and rounded, as one uniform alpha scale writes it.
TextureCookMipLevel ScaledAlpha(TextureCookMipLevel level, double scale)
{
    for (size_t i = 3; i < level.Bytes.size(); i += 4)
        level.Bytes[i] = static_cast<uint8>(std::clamp(std::floor(level.Bytes[i] * scale + 0.5), 0.0, 255.0));
    return level;
}

// `level` with every nonzero alpha byte one code lower.
TextureCookMipLevel OneCodeLower(TextureCookMipLevel level)
{
    for (size_t i = 3; i < level.Bytes.size(); i += 4)
        level.Bytes[i] = level.Bytes[i] > 0 ? static_cast<uint8>(level.Bytes[i] - 1) : 0;
    return level;
}

// A dense leaf atlas: alpha 255 except one hole per 32 x 32 cell, 18 by 9 texels at alpha 0.
TextureCookMipLevel DenseLeafPattern()
{
    TextureCookMipLevel image = SparseLeafPattern();
    for (size_t i = 3; i < image.Bytes.size(); i += 4)
        image.Bytes[i] = static_cast<uint8>(255 - image.Bytes[i]);
    return image;
}

// The scales a test tries against the chosen one: none of them may come nearer level 0's share.
constexpr double kOtherScales[] = {0.25, 0.5, 0.8, 1.25, 2.0, 4.0, 16.0};

// The leaves of a thin (about 14 % covered) and a dense (about 60 %) ScatteredLeafPattern.
constexpr uint32 kThinLeaves = 78;
constexpr uint32 kDenseLeaves = 473;

// The next value of a fixed LCG that advances `state`, in [0, 2^24).
int NextScatterValue(uint32& state)
{
    state = state * 1664525u + 1013904223u;
    return static_cast<int>(state >> 8);
}

// A 256 x 256 leaf atlas: `leaves` leaves, 18 by 9 texels at alpha 255, on alpha 0, at places that a
// fixed LCG scatters with wrap. It does not repeat, so its small levels vary from texel to texel as
// an authored atlas does.
TextureCookMipLevel ScatteredLeafPattern(uint32 leaves)
{
    constexpr int kSize = 256, kHalfWidth = 9, kHalfHeight = 5;
    constexpr float kRadiusX = 9.0f, kRadiusY = 4.5f;
    TextureCookMipLevel image;
    image.Width = kSize;
    image.Height = kSize;
    for (int texel = 0; texel < kSize * kSize; ++texel)
        image.Bytes.insert(image.Bytes.end(), {uint8(40), uint8(120), uint8(60), uint8(0)});
    uint32 state = 12345u;
    for (uint32 leaf = 0; leaf < leaves; ++leaf)
    {
        const int centerX = NextScatterValue(state) % kSize, centerY = NextScatterValue(state) % kSize;
        for (int dy = -kHalfHeight; dy <= kHalfHeight; ++dy)
            for (int dx = -kHalfWidth; dx <= kHalfWidth; ++dx)
            {
                const float ex = dx / kRadiusX, ey = dy / kRadiusY;
                if (ex * ex + ey * ey > 1.0f)
                    continue;
                const int x = (centerX + dx + kSize) % kSize, y = (centerY + dy + kSize) % kSize;
                image.Bytes[(static_cast<size_t>(y) * kSize + x) * 4 + 3] = 255;
            }
    }
    return image;
}

// The levels of `image` cooked to `output` under `settings`, decoded to RGBA8.
std::vector<TextureCookMipLevel> CookedLevels(const TextureCookMipLevel& image, TextureCookOutput output,
                                              const TextureCookSettings& settings)
{
    TextureCookInputs inputs;
    inputs.Settings = settings;
    inputs.ColorSpace = TextureColorSpace::SRGB;
    const auto source = CoverageTga(image);
    std::vector<uint8> ktx;
    std::string error;
    EXPECT_TRUE(CookTexture(source.data(), source.size(), "leaf.tga", ".tga", inputs, output, ktx, error)) << error;
    TextureAsset cooked(GUID::Generate(), "leaf.ktx2");
    EXPECT_TRUE(cooked.LoadFromData(Vector<uint8>(ktx.begin(), ktx.end())));
    std::vector<TextureCookMipLevel> levels;
    for (const auto& mip : cooked.GetMipChain())
    {
        TextureCookMipLevel level;
        level.Width = mip.Width;
        level.Height = mip.Height;
        const uint8* bytes = cooked.GetPixelData() + mip.Offset;
        if (cooked.GetFormat() == TextureFormat::BC7)
            EXPECT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC7, mip.Width, mip.Height, bytes, mip.Size, level.Bytes));
        else
            level.Bytes.assign(bytes, bytes + mip.Size);
        levels.push_back(std::move(level));
    }
    return levels;
}
} // namespace

// Each level of the kept chain holds the sampled coverage nearest level 0's share among the
// uniform alpha scales: never farther than the ordinary level or any other scale. RGB, level 0
// and zero alpha stay.
TEST(TextureAlphaCoverage, EveryMipHoldsTheSampledShareNearestLevelZeroWithoutChangingRgbOrBase)
{
    using TestOracle::SampledAlphaCoverage;
    for (const auto extent : {std::array<uint32, 2>{33, 17}, {32, 16}, {65, 1}, {1, 65}, {1, 1}})
        for (const bool srgb : {false, true})
            for (const float cutoff : {0.0f, 127.0f / 255.0f, 0.5f, 128.0f / 255.0f, 0.538f, 1.0f})
            {
                SCOPED_TRACE(extent[0]);
                SCOPED_TRACE(extent[1]);
                SCOPED_TRACE(cutoff);
                const auto base = CoveragePattern(extent[0], extent[1]);
                TextureCookSettings settings;
                settings.PreserveAlphaCoverage = true;
                settings.AlphaCoverageCutoff = cutoff;
                const auto count = ComputeTextureCookMipCount(extent[0], extent[1], settings);
                std::vector<TextureCookMipLevel> ordinary{base}, corrected{base};
                ASSERT_TRUE(BuildTextureCookMipChain(ordinary, count, false, srgb, TextureCookSettings{}));
                ASSERT_TRUE(BuildTextureCookMipChain(corrected, count, false, srgb, settings));
                ASSERT_EQ(corrected.size(), ordinary.size());
                EXPECT_EQ(corrected[0].Bytes, base.Bytes);
                const double share = SampledAlphaCoverage(base, cutoff);
                for (size_t level = 0; level < count; ++level)
                {
                    SCOPED_TRACE(level);
                    const auto& before = ordinary[level];
                    const auto& after = corrected[level];
                    EXPECT_EQ(after.Width, before.Width);
                    EXPECT_EQ(after.Height, before.Height);
                    for (size_t i = 0; i < after.Bytes.size(); ++i)
                        if (i % 4 != 3)
                        {
                            EXPECT_EQ(after.Bytes[i], before.Bytes[i]);
                        }
                    for (size_t i = 3; i < after.Bytes.size(); i += 4)
                        if (before.Bytes[i] == 0)
                        {
                            EXPECT_EQ(after.Bytes[i], 0);
                        }
                    if (level == 0 || cutoff == 0.0f)
                        continue;
                    const double kept = std::abs(SampledAlphaCoverage(after, cutoff) - share);
                    EXPECT_LE(kept, std::abs(SampledAlphaCoverage(before, cutoff) - share) + 1e-12);
                    for (const double scale : kOtherScales)
                        EXPECT_LE(kept, std::abs(SampledAlphaCoverage(ScaledAlpha(before, scale), cutoff) - share) + 1e-12)
                            << "scale " << scale;
                }
            }
}

// The sparse leaf card that thinned out at distance: every level holds the sampled share nearest
// level 0's, the levels with room for it within kShareTolerance. A level scaled up takes the
// smallest scale that reaches its coverage: one code less on every texel falls short of it.
TEST(TextureAlphaCoverage, ASparseLeafCardHoldsTheNearestSampledShareAtTheSmallestScale)
{
    using TestOracle::SampledAlphaCoverage;
    constexpr float kCutoff = 0.5f;
    constexpr double kShareTolerance = 0.1; // relative to level 0's share
    // A level with this many passing texels has room for one scale to land within the tolerance.
    // The pattern repeats one leaf per cell, so at 16 x 16 (33 passing texels) one scale reaches
    // only 0.110 of 0.128.
    constexpr double kRoomyLevelTexels = 64.0;
    const auto base = SparseLeafPattern();
    TextureCookSettings settings;
    settings.PreserveAlphaCoverage = true;
    settings.AlphaCoverageCutoff = kCutoff;
    const auto count = ComputeTextureCookMipCount(base.Width, base.Height, settings);
    std::vector<TextureCookMipLevel> ordinary{base}, corrected{base};
    ASSERT_TRUE(BuildTextureCookMipChain(ordinary, count, false, true, TextureCookSettings{}));
    ASSERT_TRUE(BuildTextureCookMipChain(corrected, count, false, true, settings));
    const double share = SampledAlphaCoverage(base, kCutoff);
    ASSERT_GT(share, 0.1);
    for (size_t level = 1; level < count; ++level)
    {
        SCOPED_TRACE(level);
        const double kept = SampledAlphaCoverage(corrected[level], kCutoff);
        const double plain = SampledAlphaCoverage(ordinary[level], kCutoff);
        std::cout << "sparse-leaf level=" << level << " size=" << corrected[level].Width << " ordinary=" << plain
                  << " kept=" << kept << '\n';
        EXPECT_LE(std::abs(kept - share), std::abs(plain - share) + 1e-12);
        if (share * corrected[level].Width * corrected[level].Height >= kRoomyLevelTexels)
            EXPECT_NEAR(kept, share, kShareTolerance * share);
        if (kept > plain)
            EXPECT_LT(SampledAlphaCoverage(OneCodeLower(corrected[level]), kCutoff), kept)
                << "a smaller scale reaches the same coverage";
    }
}

// A chain that keeps its coverage ends at its smallest level of 16 texels or more: a 2 x 2 or 1 x 1
// level holds so few values that its share sits far from level 0's. The builder refuses a longer
// count and takes the kept count whatever MipLimit is. Without coverage the chain keeps every
// level to 1 x 1.
TEST(TextureAlphaCoverage, AKeptChainEndsAtItsSmallestCorrectedLevel)
{
    struct Extent
    {
        uint32 Width, Height, KeptLevels;
    };
    TextureCookSettings ordinary, kept;
    kept.PreserveAlphaCoverage = true;
    for (const Extent& extent : {Extent{256, 256, 7}, {1024, 4, 7}, {19, 13, 2}, {4, 4, 1}, {3, 5, 1}})
    {
        SCOPED_TRACE(extent.Width);
        SCOPED_TRACE(extent.Height);
        EXPECT_EQ(ComputeTextureCookMipCount(extent.Width, extent.Height, kept), extent.KeptLevels);
        EXPECT_EQ(ComputeTextureCookMipCount(extent.Width, extent.Height, ordinary),
                  static_cast<uint32>(std::bit_width(std::max(extent.Width, extent.Height))));
    }
    kept.MipLimit = 3;
    EXPECT_EQ(ComputeTextureCookMipCount(256, 256, kept), 3u);
    kept.MipLimit = 0;
    kept.MipsEnabled = false;
    EXPECT_EQ(ComputeTextureCookMipCount(256, 256, kept), 1u);
    kept.MipsEnabled = true;
    for (const auto& card : {SparseLeafPattern(), DenseLeafPattern()})
    {
        const uint32 count = ComputeTextureCookMipCount(card.Width, card.Height, kept);
        std::vector<TextureCookMipLevel> corrected{card}, longer{card};
        ASSERT_TRUE(BuildTextureCookMipChain(corrected, count, false, true, kept));
        EXPECT_EQ(corrected.back().Width, 4u);
        EXPECT_EQ(corrected.back().Height, 4u);
        std::string error;
        EXPECT_FALSE(BuildTextureCookMipChain(longer, count + 1, false, true, kept, &error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(longer.size(), 1u);
        TextureCookSettings limited = kept;
        limited.MipLimit = 2;
        std::vector<TextureCookMipLevel> pastTheLimit{card};
        EXPECT_TRUE(BuildTextureCookMipChain(pastTheLimit, count, false, true, limited)) << "MipLimit does not cap it";
    }
}

// A thin and a dense leaf atlas that keep their coverage hold level 0's trilinear alpha-test share
// at every LOD past their last corrected level, to past where the whole chain ends, cooked
// uncompressed and BC7: the sampler holds the last corrected level there.
TEST(TextureAlphaCoverage, ACoverageKeptCookHoldsLevelZerosShareAtEveryLodPastItsLastCorrectedLevel)
{
    using TestOracle::TrilinearAlphaCoverage;
    constexpr float kCutoff = 0.5f;
    // Relative to level 0's share. The 4 x 4 level keeps the share of its quarter-texel samples; a
    // sampler at any UV reads up to about 15 % from it.
    constexpr double kShareTolerance = 0.2;
    constexpr double kLastCorrectedLod = 6.0; // the 4 x 4 level of a 256 x 256 atlas
    constexpr double kPastTheWholeChainLod = 9.0; // one past the 1 x 1 level
    constexpr double kLodStep = 0.25;
    std::vector<TextureCookOutput> outputs{TextureCookOutput::Uncompressed};
    if (IsTextureCookEncoderAvailable())
        outputs.push_back(TextureCookOutput::BC7);
    TextureCookSettings settings;
    settings.Usage = TextureCookUsage::Color;
    settings.PreserveAlphaCoverage = true;
    settings.AlphaCoverageCutoff = kCutoff;
    for (const uint32 leaves : {kThinLeaves, kDenseLeaves})
        for (const TextureCookOutput output : outputs)
        {
            SCOPED_TRACE(leaves);
            SCOPED_TRACE(TextureCookOutputName(output));
            const auto chain = CookedLevels(ScatteredLeafPattern(leaves), output, settings);
            ASSERT_FALSE(chain.empty());
            const double share = TrilinearAlphaCoverage(chain, 0.0, kCutoff);
            for (double lod = kLastCorrectedLod; lod <= kPastTheWholeChainLod; lod += kLodStep)
            {
                const double kept = TrilinearAlphaCoverage(chain, lod, kCutoff);
                EXPECT_NEAR(kept, share, kShareTolerance * share) << "lod " << lod;
            }
        }
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in: the BC7 cook was not checked";
}

// A texture that does not keep its coverage cooks its whole chain to 1 x 1, every level the shared
// builder's ordinary level, byte for byte.
TEST(TextureAlphaCoverage, ACookWithoutCoverageKeepsItsWholeChainByteForByte)
{
    const auto image = ScatteredLeafPattern(kThinLeaves);
    TextureCookSettings settings;
    settings.Usage = TextureCookUsage::Color;
    const auto cooked = CookedLevels(image, TextureCookOutput::Uncompressed, settings);
    std::vector<TextureCookMipLevel> ordinary{image};
    ASSERT_TRUE(BuildTextureCookMipChain(ordinary, static_cast<uint32>(std::bit_width(image.Width)), false, true,
                                         settings));
    ASSERT_EQ(cooked.size(), ordinary.size());
    EXPECT_EQ(cooked.back().Width, 1u);
    for (size_t level = 0; level < cooked.size(); ++level)
        EXPECT_EQ(cooked[level].Bytes, ordinary[level].Bytes) << "level " << level;
}

// A level of one block that no scale keeps through BC7 ships the try whose decoded coverage is
// nearest the rule's, among all the scales that give the rule's value before encoding. The test
// takes the first of a fixed list of noisy 8 x 8 cards whose 4 x 4 level BC7 cannot keep, and
// where that nearest try beats the scale that changes the alpha least.
TEST(TextureAlphaCoverage, ALevelOfOneBlockThatBC7CannotKeepShipsTheNearestDecodedTry)
{
    using TestOracle::SampledAlphaCoverage;
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "no BC encoder compiled in";
    constexpr float kCutoff = 0.5f;
    constexpr uint32 kCards = 64;
    const auto decoded = [](const TextureCookMipLevel& block) {
        std::vector<uint8> payload, rgba;
        std::string error;
        EXPECT_TRUE(CompressTextureCookLevel(block, false, TextureCookOutput::BC7, 0, payload, error, {}, nullptr, true))
            << error;
        EXPECT_TRUE(DecodeBlockPayloadRGBA8(TextureFormat::BC7, block.Width, block.Height, payload.data(),
                                            payload.size(), rgba));
        return TextureCookMipLevel{rgba, block.Width, block.Height};
    };
    for (uint32 seed = 1; seed <= kCards; ++seed)
    {
        auto card = CoveragePattern(8, 8);
        uint32 state = seed * 2654435761u;
        for (size_t i = 3; i < card.Bytes.size(); i += 4)
        {
            state = state * 1664525u + 1013904223u;
            card.Bytes[i] = static_cast<uint8>(state >> 24);
        }
        TextureCookSettings settings;
        std::vector<TextureCookMipLevel> ordinary{card}, corrected{card};
        ASSERT_TRUE(BuildTextureCookMipChain(ordinary, 2, false, false, settings));
        settings.PreserveAlphaCoverage = true;
        settings.AlphaCoverageCutoff = kCutoff;
        ASSERT_TRUE(BuildTextureCookMipChain(corrected, 2, false, false, settings));
        const double rule =
            TestOracle::NearestReachableCoverage(ordinary[1], kCutoff, SampledAlphaCoverage(card, kCutoff));
        const std::vector<double> scales = TestOracle::ScalesGivingCoverage(ordinary[1], kCutoff, rule);
        if (scales.empty())
            continue;
        // The scale of the rule nearest 1, which changes the alpha least: what the level ships
        // without the decoded check.
        const double nearestOne = *std::min_element(scales.begin(), scales.end(), [](double a, double b) {
            return std::abs(a - 1.0) < std::abs(b - 1.0);
        });
        double nearest = -1.0;
        for (const double scale : scales)
        {
            const double coverage = SampledAlphaCoverage(decoded(ScaledAlpha(ordinary[1], scale)), kCutoff);
            const bool nearer = nearest < 0.0 || std::abs(coverage - rule) < std::abs(nearest - rule) ||
                                (std::abs(coverage - rule) == std::abs(nearest - rule) && coverage < nearest);
            if (nearer)
                nearest = coverage;
        }
        const double unchecked = SampledAlphaCoverage(decoded(ScaledAlpha(ordinary[1], nearestOne)), kCutoff);
        // A card pins the fallback when BC7 keeps no scale of the rule, and the nearest try is
        // nearer than the scale that changes the alpha least.
        if (nearest == rule || std::abs(unchecked - rule) <= std::abs(nearest - rule))
            continue;
        std::cout << "fallback card seed=" << seed << " rule=" << rule << " nearest=" << nearest
                  << " unchecked=" << unchecked << std::endl;
        EXPECT_EQ(SampledAlphaCoverage(decoded(corrected[1]), kCutoff), nearest);
        return;
    }
    FAIL() << "no card of the list pins the fallback";
}

TEST(TextureAlphaCoverage, UniformCoverageKeepsIdentity)
{
    for (uint8 alpha : {uint8(0), uint8(127), uint8(128), uint8(255)})
        for (float cutoff : {0.0f, 0.5f, 1.0f})
        {
            auto base = CoveragePattern(16, 16);
            for (size_t i = 3; i < base.Bytes.size(); i += 4)
                base.Bytes[i] = alpha;
            TextureCookSettings settings;
            settings.PreserveAlphaCoverage = true;
            settings.AlphaCoverageCutoff = cutoff;
            const auto count = ComputeTextureCookMipCount(base.Width, base.Height, settings);
            std::vector<TextureCookMipLevel> ordinary{base}, corrected{base};
            ASSERT_TRUE(BuildTextureCookMipChain(ordinary, count, false, true, TextureCookSettings{}));
            ASSERT_TRUE(BuildTextureCookMipChain(corrected, count, false, true, settings));
            for (size_t i = 0; i < ordinary.size(); ++i)
                EXPECT_EQ(corrected[i].Bytes, ordinary[i].Bytes);
        }
}

TEST(TextureAlphaCoverage, MalformedActiveChainIsRefusedBeforeMutation)
{
    const auto good = CoveragePattern(3, 5);
    TextureCookSettings settings;
    settings.PreserveAlphaCoverage = true;
    for (int bad = 0; bad < 6; ++bad)
    {
        std::vector<TextureCookMipLevel> chain{good};
        uint32 count = ComputeTextureCookMipCount(good.Width, good.Height, settings);
        if (bad == 0)
            chain.clear();
        if (bad == 1)
            chain[0].Bytes.pop_back();
        if (bad == 2)
            chain[0].Width = 0;
        if (bad == 3)
            chain.push_back(good);
        if (bad == 4)
            count = 0;
        if (bad == 5)
            count = 5;
        auto before = chain;
        std::string error;
        EXPECT_FALSE(BuildTextureCookMipChain(chain, count, false, true, settings, &error));
        EXPECT_FALSE(error.empty());
        ASSERT_EQ(chain.size(), before.size());
        for (size_t i = 0; i < chain.size(); ++i)
            EXPECT_EQ(chain[i].Bytes, before[i].Bytes);
    }
}

TEST(TextureAlphaCoverage, DisabledBytesAndKeysAreIdenticalAndActiveCutoffRekeys)
{
    const auto base = CoveragePattern(19, 13);
    const auto source = CoverageTga(base);
    TextureCookInputs normal;
    normal.Settings.Compression = TextureCookCompression::None;
    normal.ColorSpace = TextureColorSpace::SRGB;
    auto disabled = normal;
    disabled.Settings.AlphaCoverageCutoff = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(ComputeTextureCookConfigHash(normal, TextureCookOutput::Uncompressed),
              ComputeTextureCookConfigHash(disabled, TextureCookOutput::Uncompressed));
    std::vector<uint8> legacy, inert, active, changed;
    std::string error;
    ASSERT_TRUE(CookTexture(source.data(), source.size(), "fixture.tga", ".tga", normal, TextureCookOutput::Uncompressed, legacy, error)) << error;
    ASSERT_TRUE(CookTexture(source.data(), source.size(), "fixture.tga", ".tga", disabled, TextureCookOutput::Uncompressed, inert, error)) << error;
    EXPECT_EQ(inert, legacy);
    auto enabled = normal;
    enabled.Settings.PreserveAlphaCoverage = true;
    ASSERT_TRUE(CookTexture(source.data(), source.size(), "fixture.tga", ".tga", enabled, TextureCookOutput::Uncompressed, active, error)) << error;
    EXPECT_NE(active, legacy);
    const auto enabledHash = ComputeTextureCookConfigHash(enabled, TextureCookOutput::Uncompressed);
    EXPECT_NE(enabledHash, ComputeTextureCookConfigHash(normal, TextureCookOutput::Uncompressed));
    enabled.Settings.AlphaCoverageCutoff = std::nextafter(0.5f, 1.0f);
    EXPECT_NE(enabledHash, ComputeTextureCookConfigHash(enabled, TextureCookOutput::Uncompressed));
    enabled.Settings.AlphaCoverageCutoff = 0.9f;
    ASSERT_TRUE(CookTexture(source.data(), source.size(), "fixture.tga", ".tga", enabled, TextureCookOutput::Uncompressed, changed, error)) << error;
    EXPECT_NE(changed, active);
    auto edited = source;
    edited.back() = 77;
    EXPECT_NE(ComputeTextureCookSourceHash(source.data(), source.size()), ComputeTextureCookSourceHash(edited.data(), edited.size()));
}

TEST(TextureAlphaCoverage, CookedKtxMatchesSharedBuilderAfterSwizzleAtEveryLevel)
{
    auto base = CoveragePattern(31, 17);
    const auto source = CoverageTga(base);
    TextureCookInputs inputs;
    inputs.Settings.PreserveAlphaCoverage = true;
    inputs.Settings.AlphaCoverageCutoff = 0.538f;
    inputs.Settings.Compression = TextureCookCompression::None;
    inputs.ColorSpace = TextureColorSpace::SRGB;
    std::memcpy(inputs.Swizzle, "gbar", 4);
    for (size_t i = 0; i < base.Bytes.size(); i += 4)
    {
        const std::array<uint8, 4> p = {base.Bytes[i], base.Bytes[i + 1], base.Bytes[i + 2], base.Bytes[i + 3]};
        base.Bytes[i] = p[1];
        base.Bytes[i + 1] = p[2];
        base.Bytes[i + 2] = p[3];
        base.Bytes[i + 3] = p[0];
    }
    std::vector<TextureCookMipLevel> expected{base};
    ASSERT_TRUE(BuildTextureCookMipChain(expected, ComputeTextureCookMipCount(31, 17, inputs.Settings), false, true, inputs.Settings));
    std::vector<uint8> ktx;
    std::string error;
    ASSERT_TRUE(CookTexture(source.data(), source.size(), "fixture.tga", ".tga", inputs, TextureCookOutput::Uncompressed, ktx, error)) << error;
    TextureAsset cooked(GUID::Generate(), "coverage.ktx2");
    ASSERT_TRUE(cooked.LoadFromData(Vector<uint8>(ktx.begin(), ktx.end())));
    const auto& actual = cooked.GetMipChain();
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t level = 0; level < actual.size(); ++level)
    {
        EXPECT_EQ(actual[level].Width, expected[level].Width);
        EXPECT_EQ(actual[level].Height, expected[level].Height);
        const auto* bytes = cooked.GetPixelData() + actual[level].Offset;
        EXPECT_EQ(std::vector<uint8>(bytes, bytes + actual[level].Size), expected[level].Bytes);
    }
}

namespace
{
class TextureCoverageCache : public testing::Test
{
  protected:
    std::filesystem::path m_Root = std::filesystem::temp_directory_path() / ("ge-coverage-" + GUID::Generate().ToString());
    std::filesystem::path m_SourcePath;
    // The folder under m_Root that holds the derived cache (its Tex folder holds the artifacts).
    std::filesystem::path m_CacheFolder = "Derived";
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    std::unique_ptr<FileSystem::FileReadQueue> m_ReadQueue;
    std::unique_ptr<AssetManager> m_Assets;
    GUID m_Guid;
    size_t m_Workers = 2;

    void Write(const std::vector<uint8>& bytes)
    {
        std::ofstream stream(m_SourcePath, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        ASSERT_TRUE(stream.good());
    }
    void SetUp() override
    {
        std::filesystem::create_directories(m_Root / "Assets");
        m_SourcePath = m_Root / "Assets" / "leaf.tga";
        Write(CoverageTga(CoveragePattern(19, 13)));
        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(m_Workers);
        m_ReadQueue = std::make_unique<FileSystem::FileReadQueue>(*m_Pool);
        m_Assets = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Assets->Initialize(m_ReadQueue.get()));
        AssetSourceDesc source;
        source.Alias = "project";
        source.Root = m_Root / "Assets";
        source.AuthoritativeDbFile = m_Root / "AssetDatabase.assetdb";
        source.CacheRoot = m_Root / m_CacheFolder / "AssetDatabase";
        source.RequiresScan = true;
        ASSERT_TRUE(m_Assets->RegisterSource(source));
        m_Assets->WaitForStartupScan(source.Alias);
        m_Guid = m_Assets->ResolveAssetGuid(m_SourcePath, source.Alias);
        ASSERT_FALSE(m_Guid.IsNull());
        const auto cacheRoot = m_Assets->GetRegistry().TryGetCacheRoot(m_Guid);
        ASSERT_TRUE(cacheRoot.has_value());
        ASSERT_EQ(cacheRoot->lexically_normal(), (m_Root / m_CacheFolder).lexically_normal());
        Set(kTextureCompressionMetaKey, "none");
        Set(kTextureColorSpaceMetaKey, "srgb");
    }
    void TearDown() override
    {
        m_Assets.reset();
        m_ReadQueue.reset();
        m_Pool.reset();
        std::error_code error;
        std::filesystem::remove_all(FileSystem::ExtendedLengthPath(m_Root), error);
    }
    void Set(const char* key, const std::string& value)
    {
        ASSERT_TRUE(m_Assets->GetRegistry().SetMetaValue(m_SourcePath, key, value));
    }
    std::vector<std::filesystem::path> Artifacts()
    {
        std::vector<std::filesystem::path> result;
        if (std::filesystem::exists(m_Root / m_CacheFolder / "Tex"))
            for (const auto& file : std::filesystem::directory_iterator(m_Root / m_CacheFolder / "Tex"))
                if (file.path().extension() == ".ktx2")
                    result.push_back(file.path());
        return result;
    }
    std::vector<uint8> Read(const std::filesystem::path& path)
    {
        std::ifstream stream(path, std::ios::binary);
        return std::vector<uint8>(std::istreambuf_iterator<char>(stream), {});
    }
    // Loads the texture for a device whose transcode target is `target`, adds the load's log lines
    // to `lines`, and returns the format the texture loaded in.
    TextureFormat LoadFor(TextureGpuTranscodeTarget target, std::vector<std::string>& lines)
    {
        TextureAsset::SetGpuTranscodeTarget(target);
        TextureAsset texture(m_Guid, m_SourcePath);
        TestLog::ScopedEngineLogCapture capture(&lines);
        EXPECT_TRUE(texture.Load());
        Logger::Log::Flush();
        return texture.GetFormat();
    }
};

// The same project on an inline pool: an async load runs its reader and its decode on this thread.
// CookTheSource cooks a source whose size no other buffer of a hit has, and keeps the cooked load. The source is
// larger than the 64 KiB buffer a digest folds through, so only a read of the whole source asks for its size.
class TextureCoverageCacheInline : public TextureCoverageCache
{
  protected:
    TextureCoverageCacheInline() { m_Workers = 0; }

    size_t m_SourceSize = 0;
    std::unique_ptr<TextureAsset> m_Cooked;

    void CookTheSource()
    {
        Write(CoverageTga(CoveragePattern(131, 127)));
        m_SourceSize = static_cast<size_t>(std::filesystem::file_size(m_SourcePath));
        AssetManager::ScopedThreadAssetManager context(m_Assets.get());
        m_Cooked = std::make_unique<TextureAsset>(m_Guid, m_SourcePath);
        ASSERT_TRUE(m_Cooked->Load());
        ASSERT_GT(m_Cooked->GetMipChain().size(), 1u);
        ASSERT_EQ(Artifacts().size(), 1u);
    }
};

// The same project with its derived cache so deep that its Tex folder has kTexFolderLength characters: less than
// the 248 of a plain folder path, so the project opens as before, but an artifact path in it passes the 260
// characters of a plain Windows file path.
class TextureCoverageCacheUnderALongPath : public TextureCoverageCache
{
  protected:
    static constexpr size_t kTexFolderLength = 205;
    // In characters: a plain Windows file path of this length or more does not open.
    static constexpr size_t kPlainPathLimit = 260;
    TextureCoverageCacheUnderALongPath()
    {
        const size_t used = (m_Root / "Tex").native().size() + 1;
        if (used < kTexFolderLength)
            m_CacheFolder = std::string(kTexFolderLength - used, 'd');
    }
};

void ExpectSamePayload(const TextureAsset& got, const TextureAsset& want)
{
    ASSERT_EQ(got.GetDataSize(), want.GetDataSize());
    ASSERT_EQ(got.GetMipChain().size(), want.GetMipChain().size());
    EXPECT_EQ(0, std::memcmp(got.GetPixelData(), want.GetPixelData(), static_cast<size_t>(want.GetDataSize())));
}

// The cooks to `output` that `lines` log.
size_t CooksTo(const std::vector<std::string>& lines, TextureCookOutput output)
{
    return TestLog::CountLinesContaining(lines, std::string("-> ") + TextureCookOutputName(output) + " started");
}
} // namespace

TEST_F(TextureCoverageCache, WorkerRecookRekeysCoverageCutoffAndSourceAndRetiresTheOldSource)
{
    AssetManager::ScopedThreadAssetManager context(m_Assets.get());
    // 19 x 13 holds five levels to 1 x 1; with coverage kept it ends at 9 x 6, its last level of
    // 16 texels or more.
    constexpr size_t kWholeChain = 5, kKeptChain = 2;
    auto cook = [this](size_t levels)
    {
        TextureAsset texture(m_Guid, m_SourcePath);
        EXPECT_TRUE(texture.Load());
        EXPECT_EQ(texture.GetMipChain().size(), levels);
    };
    cook(kWholeChain);
    auto artifacts = Artifacts();
    ASSERT_EQ(artifacts.size(), 1u);
    const auto originalName = artifacts[0];
    const auto originalBytes = Read(originalName);
    Set(kTextureAlphaCoverageMetaKey, "0");
    Set(kTextureAlphaCutoffMetaKey, "nan");
    cook(kWholeChain);
    EXPECT_EQ(Artifacts(), artifacts);
    EXPECT_EQ(Read(originalName), originalBytes);

    Set(kTextureAlphaCoverageMetaKey, "1");
    Set(kTextureAlphaCutoffMetaKey, ".538");
    cook(kKeptChain);
    auto covered = Artifacts();
    ASSERT_EQ(std::erase(covered, originalName), 1u) << "a cook with other settings removed the source's first artifact";
    ASSERT_EQ(covered.size(), 1u);
    EXPECT_NE(Read(covered[0]), originalBytes);
    Set(kTextureAlphaCutoffMetaKey, ".9");
    cook(kKeptChain);
    const auto ofTheOldSource = Artifacts();
    ASSERT_EQ(ofTheOldSource.size(), 3u);
    auto edited = CoveragePattern(19, 13);
    edited.Bytes[3] = 255;
    Write(CoverageTga(edited));
    cook(kKeptChain);
    auto changedSource = Artifacts();
    ASSERT_EQ(changedSource.size(), 1u);
    for (const auto& old : ofTheOldSource)
        EXPECT_FALSE(std::filesystem::exists(old)) << old;
}

// One source cooks to two outputs. Each output keeps its own artifact, so later loads cook
// nothing; the first cook of an edited source removes the artifacts of both.
TEST_F(TextureCoverageCache, ASourceCookedToTwoOutputsKeepsBothArtifactsAndCooksNeitherAgain)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "BC encoder unavailable";
    struct RestoreTranscodeTarget
    {
        TextureGpuTranscodeTarget Target = TextureAsset::GetGpuTranscodeTarget();
        ~RestoreTranscodeTarget() { TextureAsset::SetGpuTranscodeTarget(Target); }
    } restoreTarget;
    AssetManager::ScopedThreadAssetManager context(m_Assets.get());
    Set(kTextureCompressionMetaKey, "bc7");
    std::vector<std::string> lines;
    EXPECT_NE(LoadFor(TextureGpuTranscodeTarget::RGBA32, lines), TextureFormat::BC7);
    const auto uncompressed = Artifacts();
    ASSERT_EQ(uncompressed.size(), 1u);
    EXPECT_EQ(LoadFor(TextureGpuTranscodeTarget::BC7, lines), TextureFormat::BC7);
    ASSERT_EQ(CooksTo(lines, TextureCookOutput::Uncompressed), 1u);
    ASSERT_EQ(CooksTo(lines, TextureCookOutput::BC7), 1u);
    const auto both = Artifacts();
    EXPECT_EQ(both.size(), 2u) << "the BC7 cook removed the uncompressed artifact";

    lines.clear();
    EXPECT_NE(LoadFor(TextureGpuTranscodeTarget::RGBA32, lines), TextureFormat::BC7);
    EXPECT_EQ(LoadFor(TextureGpuTranscodeTarget::BC7, lines), TextureFormat::BC7);
    EXPECT_EQ(CooksTo(lines, TextureCookOutput::Uncompressed), 0u);
    EXPECT_EQ(CooksTo(lines, TextureCookOutput::BC7), 0u);
    EXPECT_EQ(Artifacts(), both);

    // An edited source: its cook to one output removes the old source's artifact of the other output too.
    auto edited = CoveragePattern(19, 13);
    edited.Bytes[3] = 255;
    Write(CoverageTga(edited));
    lines.clear();
    EXPECT_EQ(LoadFor(TextureGpuTranscodeTarget::BC7, lines), TextureFormat::BC7);
    ASSERT_EQ(CooksTo(lines, TextureCookOutput::BC7), 1u);
    EXPECT_EQ(Artifacts().size(), 1u);
    for (const auto& old : both)
        EXPECT_FALSE(std::filesystem::exists(old)) << old;
    EXPECT_NE(LoadFor(TextureGpuTranscodeTarget::RGBA32, lines), TextureFormat::BC7);
    ASSERT_EQ(CooksTo(lines, TextureCookOutput::Uncompressed), 1u);
    EXPECT_EQ(Artifacts().size(), 2u) << "the uncompressed cook removed the BC7 artifact of the same source";
}

// A cook hit keeps the artifact's bytes as its payload: the load makes no buffer of the payload's
// size, and its levels equal those of a load that copies the file. An engine image without the
// allocation hook (a Windows Release Engine.dll) never fires the fault.
TEST_F(TextureCoverageCache, ACookHitKeepsTheArtifactBytesAsItsPayload)
{
    AssetManager::ScopedThreadAssetManager context(m_Assets.get());
    TextureAsset miss(m_Guid, m_SourcePath);
    ASSERT_TRUE(miss.Load());
    const auto artifacts = Artifacts();
    ASSERT_EQ(artifacts.size(), 1u);
    TextureAsset copied(GUID::Generate(), artifacts[0]);
    ASSERT_TRUE(copied.Load());
    ASSERT_GT(copied.GetMipChain().size(), 1u);

    TextureAsset hit(m_Guid, m_SourcePath);
    bool loaded = false;
    {
        Memory::Testing::ScopedAllocationFault fault{static_cast<size_t>(copied.GetDataSize()), 1,
                                                     Memory::Testing::FaultRepeat::Every};
        EXPECT_NO_THROW(loaded = hit.Load());
        EXPECT_FALSE(fault.Fired());
    }
    ASSERT_TRUE(loaded);
    ASSERT_EQ(hit.GetMipChain().size(), copied.GetMipChain().size());
    EXPECT_EQ(hit.GetMipChain()[0].Offset, 0u);
    for (size_t level = 0; level < copied.GetMipChain().size(); ++level)
    {
        const TextureMipDesc& want = copied.GetMipChain()[level];
        const TextureMipDesc& got = hit.GetMipChain()[level];
        ASSERT_EQ(got.Size, want.Size) << level;
        EXPECT_EQ(got.Width, want.Width) << level;
        EXPECT_EQ(got.Height, want.Height) << level;
        EXPECT_EQ(0, std::memcmp(hit.GetPixelData() + got.Offset, copied.GetPixelData() + want.Offset, want.Size))
            << level;
    }
}

// A project whose artifact path passes the 260 characters of a plain Windows path keeps its cooked artifact, and the
// next load adopts it and cooks nothing.
TEST_F(TextureCoverageCacheUnderALongPath, ACookKeepsItsArtifactAndTheNextLoadAdoptsIt)
{
    AssetManager::ScopedThreadAssetManager context(m_Assets.get());
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    TextureAsset miss(m_Guid, m_SourcePath);
    ASSERT_TRUE(miss.Load());
    const auto artifacts = Artifacts();
    ASSERT_EQ(artifacts.size(), 1u) << "the cook wrote no artifact";
    EXPECT_GE(artifacts[0].native().size(), kPlainPathLimit);

    TextureAsset hit(m_Guid, m_SourcePath);
    ASSERT_TRUE(hit.Load());
    Logger::Log::Flush();
    EXPECT_EQ(CooksTo(lines, TextureCookOutput::Uncompressed), 1u) << "the next load cooked again";
    EXPECT_EQ(Artifacts(), artifacts);
}

// In the same project, the cook of an edited source removes the older artifact.
TEST_F(TextureCoverageCacheUnderALongPath, TheCookOfAnEditedSourceRemovesTheOlderArtifact)
{
    AssetManager::ScopedThreadAssetManager context(m_Assets.get());
    TextureAsset first(m_Guid, m_SourcePath);
    ASSERT_TRUE(first.Load());
    const auto older = Artifacts();
    ASSERT_EQ(older.size(), 1u) << "the cook wrote no artifact";

    auto edited = CoveragePattern(19, 13);
    edited.Bytes[3] = 255;
    Write(CoverageTga(edited));
    TextureAsset second(m_Guid, m_SourcePath);
    ASSERT_TRUE(second.Load());
    const auto newer = Artifacts();
    ASSERT_EQ(newer.size(), 1u) << "the cook of the edited source kept the older artifact";
    EXPECT_NE(newer[0], older[0]);
    std::filesystem::path extended;
    EXPECT_FALSE(std::filesystem::exists(FileSystem::SystemPathOf(older[0], extended)));
}

TEST_F(TextureCoverageCache, InvalidEnabledMetadataRefusesWorkerLoadBeforeAnyArtifactOrRawSuccess)
{
    AssetManager::ScopedThreadAssetManager context(m_Assets.get());
    for (const auto& values : {std::array<const char*, 3>{"true", ".5", "none"},
                               {"1", "nan", "none"},
                               {"1", "1.1", "none"},
                               {"1", ".5", "bc1"},
                               {"1", ".5", "bc4"},
                               {"1", ".5", "bc5"},
                               {"1", ".5", "bc6h"}})
    {
        SCOPED_TRACE(values[0]);
        SCOPED_TRACE(values[1]);
        SCOPED_TRACE(values[2]);
        Set(kTextureAlphaCoverageMetaKey, values[0]);
        Set(kTextureAlphaCutoffMetaKey, values[1]);
        Set(kTextureCompressionMetaKey, values[2]);
        TextureAsset texture(m_Guid, m_SourcePath);
        EXPECT_FALSE(texture.Load());
        EXPECT_TRUE(Artifacts().empty());
    }
    Set(kTextureAlphaCoverageMetaKey, "0");
    Set(kTextureCompressionMetaKey, "none");
    TextureAsset disabled(m_Guid, m_SourcePath);
    EXPECT_TRUE(disabled.Load());
    EXPECT_EQ(Artifacts().size(), 1u);
}
TEST_F(TextureCoverageCache, EnabledCoverageRefusesPlaceholderPixelsAfterDecodeFailure)
{
    AssetManager::ScopedThreadAssetManager context(m_Assets.get());
    const std::string placeholder = "PNG_PLACEHOLDER_DATA";
    const Vector<uint8> bytes(placeholder.begin(), placeholder.end());
    Set(kTextureAlphaCoverageMetaKey, "1");
    Set(kTextureAlphaCutoffMetaKey, ".538");
    TextureAsset enabled(m_Guid, m_SourcePath);
    EXPECT_FALSE(enabled.LoadFromData(bytes));
    EXPECT_EQ(enabled.GetPixelData(), nullptr);
    EXPECT_TRUE(Artifacts().empty());

    // Preserve the existing disabled placeholder behavior for legacy callers.
    Set(kTextureAlphaCoverageMetaKey, "0");
    TextureAsset disabled(m_Guid, m_SourcePath);
    ASSERT_TRUE(disabled.LoadFromData(bytes));
    EXPECT_EQ(disabled.GetWidth(), 2u);
    EXPECT_EQ(disabled.GetHeight(), 2u);
    EXPECT_NE(disabled.GetPixelData(), nullptr);
    EXPECT_TRUE(Artifacts().empty());
}
#endif

// A synchronous cook hit reads no buffer of its source's size: it hashes the source through a small
// buffer and adopts the artifact. An engine image without the allocation hook (a Windows Release
// Engine.dll) never fires the fault.
TEST_F(TextureCoverageCacheInline, ASynchronousCookHitReadsNoBufferOfTheSourceSize)
{
    CookTheSource();
    AssetManager::ScopedThreadAssetManager context(m_Assets.get());
    TextureAsset hit(m_Guid, m_SourcePath);
    bool loaded = false;
    {
        Memory::Testing::ScopedAllocationFault fault{m_SourceSize, 1, Memory::Testing::FaultRepeat::Every};
        EXPECT_NO_THROW(loaded = hit.Load());
        EXPECT_FALSE(fault.Fired());
    }
    ASSERT_TRUE(loaded);
    ExpectSamePayload(hit, *m_Cooked);
}

// The reader of an async cook hit reads no buffer of the source's size, and the decode adopts the artifact.
TEST_F(TextureCoverageCacheInline, AnAsyncCookHitsReaderReadsNoBufferOfTheSourceSize)
{
    CookTheSource();
    auto result = std::make_shared<std::promise<SharedPtr<Asset>>>();
    std::future<SharedPtr<Asset>> done = result->get_future();
    AssetLoadHandle handle;
    {
        Memory::Testing::ScopedAllocationFault fault{m_SourceSize, 1, Memory::Testing::FaultRepeat::Every};
        EXPECT_NO_THROW(handle = m_Assets->LoadAsset(m_Guid, [result](Result<SharedPtr<Asset>, AssetError> loadResult) {
            result->set_value(loadResult.IsOk() ? loadResult.Value() : SharedPtr<Asset>{});
        }));
        if (fault.Fired())
        {
            // The denied read escaped the inline reader, so the load never ends; teardown would wait on it.
            (void)m_Assets.release();
            (void)m_ReadQueue.release();
            (void)m_Pool.release();
            FAIL() << "the reader read the source whole";
        }
    }
    ASSERT_EQ(done.wait_for(std::chrono::seconds(20)), std::future_status::ready);
    const SharedPtr<Asset> asset = done.get();
    const auto* texture = dynamic_cast<const TextureAsset*>(asset.get());
    ASSERT_NE(texture, nullptr);
    ExpectSamePayload(*texture, *m_Cooked);
    EXPECT_EQ(Artifacts().size(), 1u);
}
