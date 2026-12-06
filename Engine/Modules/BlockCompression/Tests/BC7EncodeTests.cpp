// The BC7 encode, decoded back. The texture cook's bytes are pinned by
// TextureCookDeterminism.Bc7PayloadsMatchTheRecordedBytes in Engine/Tests/TextureCookTests.cpp.

#include <gtest/gtest.h>

#include "BlockCompression/BC7.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::BlockCompression;

namespace
{

constexpr uint32 kBlocks = 64;
// A smooth gradient: the encode keeps each channel within this many steps.
constexpr int kGradientBound = 4;

// kBlocks blocks of a smooth gradient that differs per block, opaque.
std::vector<uint32> GradientTexels()
{
    std::vector<uint32> texels(static_cast<std::size_t>(kBlocks) * kBC7BlockTexels);
    for (uint32 block = 0; block < kBlocks; ++block)
        for (uint32 texel = 0; texel < kBC7BlockTexels; ++texel)
        {
            // R in the lowest byte, then G, B and an opaque A.
            const uint32 red = (block * 3 + texel * 2) & 0xFFu;
            const uint32 green = (200 - block - texel) & 0xFFu;
            const uint32 blue = 60 + texel;
            texels[static_cast<std::size_t>(block) * kBC7BlockTexels + texel] = red | green << 8 | blue << 16 | 0xFF000000u;
        }
    return texels;
}

// The largest difference of any channel of any texel between the source and the decoded blocks.
int WorstError(const std::vector<uint32>& texels, std::span<const uint8> blocks)
{
    int worst = 0;
    std::array<uint8, kBC7BlockTexels * 4> decoded{};
    for (uint32 block = 0; block < kBlocks; ++block)
    {
        DecodeBC7Block(std::span<const uint8, kBC7BlockBytes>(blocks.data() + block * kBC7BlockBytes, kBC7BlockBytes),
                       decoded);
        const auto* source = reinterpret_cast<const uint8*>(texels.data() + block * kBC7BlockTexels);
        for (uint32 i = 0; i < decoded.size(); ++i)
            worst = std::max(worst, std::abs(static_cast<int>(decoded[i]) - static_cast<int>(source[i])));
    }
    return worst;
}

} // namespace

TEST(BC7Encode, AGradientDecodesNearItsTexels)
{
    if (BC7EncoderInstructionSet() == "none")
        GTEST_SKIP() << "bc7e is not compiled in on this host";
    const std::vector<uint32> texels = GradientTexels();
    alignas(16) std::array<uint8, kBlocks * kBC7BlockBytes> blocks{};
    EncodeBC7Blocks(texels, blocks, BC7EncodeSettings{});
    EXPECT_LE(WorstError(texels, blocks), kGradientBound);
}

TEST(BC7Encode, TheEncoderNamesItsInstructionSet)
{
    const std::string_view set = BC7EncoderInstructionSet();
    if (set == "none")
        GTEST_SKIP() << "bc7e is not compiled in on this host";
    RecordProperty("instructionSet", std::string(set));
    EXPECT_TRUE(set == "sse4" || set == "avx2" || set == "avx512" || set == "neon") << set;
    EXPECT_NE(BC7EncoderVersion(), "none");
}
