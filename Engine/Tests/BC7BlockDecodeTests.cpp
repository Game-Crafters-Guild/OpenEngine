// The engine's BC7 decode against DirectXTex's, one block in every mode and whole levels; the library is the
// reference only here. Also the level layout and the decode refusals of every block format.

#include <gtest/gtest.h>

#include "Assets/BlockLevelLayout.h"
#include "Assets/TextureCook.h"
#include "BlockCompression/BC7.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <vector>

#if defined(GE_HAVE_DIRECTXTEX)
#include <DirectXTex.h>
#endif

namespace
{
using GameEngine::uint32;
using GameEngine::uint64;
using GameEngine::uint8;

constexpr uint32 kBC7Modes = 8;
constexpr uint32 kBC7BlockSide = 4;
constexpr size_t kBC7BlockBytes = GameEngine::TextureFormatBlockBytes(GameEngine::TextureFormat::BC7);
constexpr size_t kTexelBytes = 4;
constexpr size_t kRgba32fTexelBytes = 4 * sizeof(float);

// The DirectXTex decode of one BC7 level to RGBA8. Returns false when the library is not linked.
bool LibraryDecodeBC7(uint32 width, uint32 height, std::span<const uint8> payload, std::vector<uint8>& outRgba8)
{
#if defined(GE_HAVE_DIRECTXTEX)
    DirectX::Image source{};
    source.width = width;
    source.height = height;
    source.format = DXGI_FORMAT_BC7_UNORM;
    source.rowPitch = ((width + kBC7BlockSide - 1) / kBC7BlockSide) * kBC7BlockBytes;
    source.slicePitch = source.rowPitch * ((height + kBC7BlockSide - 1) / kBC7BlockSide);
    source.pixels = const_cast<uint8*>(payload.data());
    DirectX::ScratchImage decoded;
    if (payload.size() < source.slicePitch ||
        FAILED(DirectX::Decompress(source, DXGI_FORMAT_R8G8B8A8_UNORM, decoded)) || !decoded.GetImage(0, 0, 0))
        return false;
    const DirectX::Image* image = decoded.GetImage(0, 0, 0);
    const size_t rowBytes = static_cast<size_t>(width) * kTexelBytes;
    outRgba8.resize(rowBytes * height);
    for (uint32 y = 0; y < height; ++y)
        std::memcpy(outRgba8.data() + y * rowBytes, image->pixels + y * image->rowPitch, rowBytes);
    return true;
#else
    (void)width;
    (void)height;
    (void)payload;
    (void)outRgba8;
    return false;
#endif
}

// Fills one BC7 block with seeded random bits under the prefix of `mode`: mode m is bit m of byte 0 with the
// bits below it clear, and mode kBC7Modes is byte 0 of 0, the block with no mode.
void FillRandomBC7Block(std::span<uint8> block, uint32 mode, std::mt19937& random)
{
    const uint32 prefixMask = mode < kBC7Modes ? (2u << mode) - 1u : 0xFFu;
    const uint32 prefix = mode < kBC7Modes ? 1u << mode : 0u;
    for (uint8& byte : block)
        byte = static_cast<uint8>(random());
    block[0] = static_cast<uint8>((block[0] & ~prefixMask) | prefix);
}

// The block decode gives the bytes of the library decode in all eight modes and for a block with no mode.
// Each block is seeded random bits under its mode's prefix, so every field and partition is read.
TEST(BC7BlockDecode, MatchesTheLibraryDecodeInEveryMode)
{
    std::array<uint8, kBC7BlockBytes> block{};
    std::vector<uint8> expected;
    if (!LibraryDecodeBC7(kBC7BlockSide, kBC7BlockSide, block, expected))
        GTEST_SKIP() << "DirectXTex is not linked";
    constexpr uint32 kBlocksPerMode = 4096;
    std::mt19937 random(7818);
    std::array<uint8, kBC7BlockSide * kBC7BlockSide * kTexelBytes> decoded{};
    for (uint32 mode = 0; mode <= kBC7Modes; ++mode)
    {
        for (uint32 i = 0; i < kBlocksPerMode; ++i)
        {
            FillRandomBC7Block(block, mode, random);
            ASSERT_TRUE(LibraryDecodeBC7(kBC7BlockSide, kBC7BlockSide, block, expected));
            GameEngine::BlockCompression::DecodeBC7Block(block, decoded);
            ASSERT_TRUE(std::equal(decoded.begin(), decoded.end(), expected.begin(), expected.end()))
                << "mode " << mode << ", block " << i;
        }
    }
}

// The level decode gives the bytes of the library decode at the sizes a mip chain reaches: levels smaller than
// one block and a level whose edge blocks are partial. The blocks cycle through every mode.
TEST(BC7BlockDecode, TheLevelDecodeMatchesTheLibraryDecodeAtEverySize)
{
    struct LevelSize
    {
        uint32 Width;
        uint32 Height;
    };
    constexpr std::array<LevelSize, 4> kSizes{{{1, 1}, {2, 2}, {13, 7}, {64, 32}}};
    std::mt19937 random(7818);
    std::vector<uint8> expected;
    std::vector<uint8> decoded;
    for (const LevelSize& size : kSizes)
    {
        const uint32 blocks = ((size.Width + kBC7BlockSide - 1) / kBC7BlockSide) *
                              ((size.Height + kBC7BlockSide - 1) / kBC7BlockSide);
        std::vector<uint8> payload(blocks * kBC7BlockBytes);
        for (uint32 b = 0; b < blocks; ++b)
            FillRandomBC7Block(std::span<uint8>(payload).subspan(b * kBC7BlockBytes, kBC7BlockBytes),
                               b % (kBC7Modes + 1), random);
        if (!LibraryDecodeBC7(size.Width, size.Height, payload, expected))
            GTEST_SKIP() << "DirectXTex is not linked";
        ASSERT_TRUE(GameEngine::DecodeBlockPayloadRGBA8(GameEngine::TextureFormat::BC7, size.Width, size.Height,
                                                        payload.data(), payload.size(), decoded));
        EXPECT_EQ(decoded, expected) << size.Width << " x " << size.Height;
        EXPECT_FALSE(GameEngine::DecodeBlockPayloadRGBA8(GameEngine::TextureFormat::BC7, size.Width, size.Height,
                                                         payload.data(), payload.size() - 1, decoded))
            << "a short payload, " << size.Width << " x " << size.Height;
    }
}

// A level's sizes come from a file header. The layout refuses a level its payload does not cover, or whose decode
// does not fit the limit, at sizes where 32-bit rounding or a product wraps. A 32-bit limit stands for a 32-bit build.
TEST(BlockLevelLayout, RefusesBC7SizesWhoseArithmeticWraps)
{
    using GameEngine::MeasureBlockLevel;
    constexpr uint64 kNoLimit = std::numeric_limits<uint64>::max();
    constexpr uint64 k32BitLimit = std::numeric_limits<uint32>::max();
    const std::optional<GameEngine::BlockLevelLayout> ordinary =
        MeasureBlockLevel(13, 7, kBC7BlockBytes, kTexelBytes, 128, kNoLimit);
    ASSERT_TRUE(ordinary.has_value());
    EXPECT_EQ(ordinary->BlocksWide, 4u);
    EXPECT_EQ(ordinary->BlocksHigh, 2u);
    EXPECT_EQ(ordinary->DecodedBytes, 13u * 7u * 4u);
    EXPECT_FALSE(MeasureBlockLevel(13, 7, kBC7BlockBytes, kTexelBytes, 127, kNoLimit).has_value()) << "short payload";
    EXPECT_TRUE(MeasureBlockLevel(13, 7, kBC7BlockBytes, kTexelBytes, 128, ordinary->DecodedBytes).has_value())
        << "limit equal to the decode";
    EXPECT_FALSE(MeasureBlockLevel(13, 7, kBC7BlockBytes, kTexelBytes, 128, ordinary->DecodedBytes - 1).has_value())
        << "limit one byte under the decode";
    EXPECT_FALSE(MeasureBlockLevel(0, 7, kBC7BlockBytes, kTexelBytes, 128, kNoLimit).has_value()) << "zero width";
    EXPECT_FALSE(MeasureBlockLevel(13, 0, kBC7BlockBytes, kTexelBytes, 128, kNoLimit).has_value()) << "zero height";
    // A width at the 32-bit top rounds up to 2^30 blocks, not to 0.
    EXPECT_FALSE(MeasureBlockLevel(0xFFFFFFFFu, 1, kBC7BlockBytes, kTexelBytes, kBC7BlockBytes, kNoLimit).has_value())
        << "0xFFFFFFFF x 1, one block";
    const std::optional<GameEngine::BlockLevelLayout> wide =
        MeasureBlockLevel(0xFFFFFFFFu, 1, kBC7BlockBytes, kTexelBytes, uint64{1} << 34, kNoLimit);
    ASSERT_TRUE(wide.has_value());
    EXPECT_EQ(wide->BlocksWide, 1u << 30);
    // The payload fits a 32-bit build and the decode (2^32 bytes) does not.
    EXPECT_FALSE(MeasureBlockLevel(32768, 32768, kBC7BlockBytes, kTexelBytes, uint64{1} << 30, k32BitLimit).has_value())
        << "32768 x 32768";
    EXPECT_TRUE(MeasureBlockLevel(32768, 32768, kBC7BlockBytes, kTexelBytes, uint64{1} << 30, kNoLimit).has_value())
        << "32768 x 32768, no limit";
    // In 32 bits the payload bound and the decode size both wrap to 0.
    EXPECT_FALSE(MeasureBlockLevel(65536, 65536, kBC7BlockBytes, kTexelBytes, uint64{1} << 32, k32BitLimit).has_value())
        << "65536 x 65536";
    // A decode of 2^64 bytes, and the largest level: no 64-bit product wraps either.
    EXPECT_FALSE(MeasureBlockLevel(0x80000000u, 0x80000000u, kBC7BlockBytes, kTexelBytes, kNoLimit, kNoLimit).has_value())
        << "2^31 x 2^31";
    EXPECT_FALSE(MeasureBlockLevel(0xFFFFFFFFu, 0xFFFFFFFFu, kBC7BlockBytes, kTexelBytes, kNoLimit, kNoLimit).has_value())
        << "0xFFFFFFFF square";
}

// The other block formats and the size each decodes to: BC1, BC4 and BC5 to RGBA8, BC6H to RGBA32F.
struct BlockFormatSizes
{
    const char* Name;
    GameEngine::TextureFormat Format;
    uint64 TexelBytes;
};
constexpr std::array<BlockFormatSizes, 4> kOtherBlockFormats{{{"BC1", GameEngine::TextureFormat::BC1, kTexelBytes},
                                                              {"BC4", GameEngine::TextureFormat::BC4, kTexelBytes},
                                                              {"BC5", GameEngine::TextureFormat::BC5, kTexelBytes},
                                                              {"BC6H", GameEngine::TextureFormat::BC6H, kRgba32fTexelBytes}}};

// A size at the 32-bit top rounds up to 2^30 blocks, not to 0, so one block of payload does not cover it.
TEST(BlockLevelLayout, RefusesAShortPayloadAtTheTopSizesInEveryBlockFormat)
{
    using GameEngine::MeasureBlockLevel;
    constexpr uint64 kNoLimit = std::numeric_limits<uint64>::max();
    for (const BlockFormatSizes& format : kOtherBlockFormats)
    {
        const uint64 block = GameEngine::TextureFormatBlockBytes(format.Format);
        const uint64 texel = format.TexelBytes;
        const std::optional<GameEngine::BlockLevelLayout> ordinary =
            MeasureBlockLevel(13, 7, block, texel, 8 * block, kNoLimit);
        ASSERT_TRUE(ordinary.has_value()) << format.Name;
        EXPECT_EQ(ordinary->DecodedBytes, 13u * 7u * texel) << format.Name;
        EXPECT_FALSE(MeasureBlockLevel(13, 7, block, texel, 8 * block - 1, kNoLimit).has_value()) << format.Name;
        EXPECT_TRUE(MeasureBlockLevel(13, 7, block, texel, 8 * block, ordinary->DecodedBytes).has_value())
            << format.Name << ", limit equal to the decode";
        EXPECT_FALSE(MeasureBlockLevel(13, 7, block, texel, 8 * block, ordinary->DecodedBytes - 1).has_value())
            << format.Name << ", limit one byte under the decode";
        EXPECT_FALSE(MeasureBlockLevel(0xFFFFFFFDu, 1, block, texel, block, kNoLimit).has_value()) << format.Name;
        EXPECT_FALSE(MeasureBlockLevel(1, 0xFFFFFFFFu, block, texel, block, kNoLimit).has_value()) << format.Name;
    }
    // BC6H decodes to 16 bytes a texel: 16384 x 16384 is 2^32 bytes, over a 32-bit limit.
    constexpr uint64 k32BitLimit = std::numeric_limits<uint32>::max();
    const uint64 bc6hBlock = GameEngine::TextureFormatBlockBytes(GameEngine::TextureFormat::BC6H);
    EXPECT_FALSE(MeasureBlockLevel(16384, 16384, bc6hBlock, kRgba32fTexelBytes, uint64{1} << 28, k32BitLimit).has_value());
    EXPECT_TRUE(MeasureBlockLevel(16384, 16384, bc6hBlock, kRgba32fTexelBytes, uint64{1} << 28, kNoLimit).has_value());
}

// The level decodes refuse a header larger than their payload before they size their output or call the library.
TEST(BlockLevelDecode, RefusesAHeaderLargerThanItsPayloadInEveryBlockFormat)
{
    using GameEngine::TextureFormat;
    const std::array<uint8, kBC7BlockBytes> block{};
    for (const TextureFormat format : {TextureFormat::BC1, TextureFormat::BC4, TextureFormat::BC5, TextureFormat::BC7})
    {
        std::vector<uint8> decoded;
        EXPECT_FALSE(GameEngine::DecodeBlockPayloadRGBA8(format, 0xFFFFFFFDu, 1, block.data(), block.size(), decoded));
        EXPECT_TRUE(decoded.empty());
    }
    std::vector<float> decoded;
    EXPECT_FALSE(
        GameEngine::DecodeBlockPayloadRGBA32F(TextureFormat::BC6H, 1, 0xFFFFFFFFu, block.data(), block.size(), decoded));
    EXPECT_TRUE(decoded.empty());
}
} // namespace
