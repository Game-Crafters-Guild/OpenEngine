#include "BlockCompression/BC7.h"

#include <array>
#include <cstring>
#include <utility>

namespace GameEngine::BlockCompression
{

namespace
{
    constexpr uint32 kTexels = 16;
    constexpr uint32 kModeCount = 8;
    constexpr uint32 kMaxEndpoints = 6;
    constexpr uint32 kOpaqueAlpha = 255;

    // The field widths of one BC7 mode, in bits. A p-bit is per endpoint or shared by a subset's two endpoints.
    struct ModeLayout
    {
        uint32 Subsets;
        uint32 PartitionBits;
        uint32 RotationBits;
        uint32 IndexSelectionBits;
        uint32 ColorBits;
        uint32 AlphaBits;
        uint32 EndpointPBits;
        uint32 SharedPBits;
        uint32 IndexBits;
        uint32 SecondaryIndexBits;
    };

    constexpr std::array<ModeLayout, kModeCount> kModes = {{
        {3, 4, 0, 0, 4, 0, 1, 0, 3, 0},
        {2, 6, 0, 0, 6, 0, 0, 1, 3, 0},
        {3, 6, 0, 0, 5, 0, 0, 0, 2, 0},
        {2, 6, 0, 0, 7, 0, 1, 0, 2, 0},
        {1, 0, 2, 1, 5, 6, 0, 0, 2, 3},
        {1, 0, 2, 0, 7, 8, 0, 0, 2, 2},
        {1, 0, 0, 0, 7, 7, 1, 0, 4, 0},
        {2, 6, 0, 0, 5, 5, 1, 0, 2, 0},
    }};

    // Two-subset partitions: bit i is the subset of texel i.
    constexpr std::array<uint16, 64> kPartitions2 = {
        0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80,
        0xC800, 0xFFEC, 0xFE80, 0xE800, 0xFFE8, 0xFF00, 0xFFF0, 0xF000,
        0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE,
        0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C,
        0xAAAA, 0xF0F0, 0x5A5A, 0x33CC, 0x3C3C, 0x55AA, 0x9696, 0xA55A,
        0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660,
        0x0272, 0x04E4, 0x4E40, 0x2720, 0xC936, 0x936C, 0x39C6, 0x639C,
        0x9336, 0x9CC6, 0x817E, 0xE718, 0xCCF0, 0x0FCC, 0x7744, 0xEE22,
    };

    // Three-subset partitions: the subset of each texel, row-major.
    constexpr std::array<std::array<uint8, kTexels>, 64> kPartitions3 = {{
        {0, 0, 1, 1, 0, 0, 1, 1, 0, 2, 2, 1, 2, 2, 2, 2}, {0, 0, 0, 1, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2, 2, 1},
        {0, 0, 0, 0, 2, 0, 0, 1, 2, 2, 1, 1, 2, 2, 1, 1}, {0, 2, 2, 2, 0, 0, 2, 2, 0, 0, 1, 1, 0, 1, 1, 1},
        {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2}, {0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 2, 2, 0, 0, 2, 2},
        {0, 0, 2, 2, 0, 0, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1}, {0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2, 1, 1},
        {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2}, {0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2},
        {0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2}, {0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2},
        {0, 1, 1, 2, 0, 1, 1, 2, 0, 1, 1, 2, 0, 1, 1, 2}, {0, 1, 2, 2, 0, 1, 2, 2, 0, 1, 2, 2, 0, 1, 2, 2},
        {0, 0, 1, 1, 0, 1, 1, 2, 1, 1, 2, 2, 1, 2, 2, 2}, {0, 0, 1, 1, 2, 0, 0, 1, 2, 2, 0, 0, 2, 2, 2, 0},
        {0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 2, 1, 1, 2, 2}, {0, 1, 1, 1, 0, 0, 1, 1, 2, 0, 0, 1, 2, 2, 0, 0},
        {0, 0, 0, 0, 1, 1, 2, 2, 1, 1, 2, 2, 1, 1, 2, 2}, {0, 0, 2, 2, 0, 0, 2, 2, 0, 0, 2, 2, 1, 1, 1, 1},
        {0, 1, 1, 1, 0, 1, 1, 1, 0, 2, 2, 2, 0, 2, 2, 2}, {0, 0, 0, 1, 0, 0, 0, 1, 2, 2, 2, 1, 2, 2, 2, 1},
        {0, 0, 0, 0, 0, 0, 1, 1, 0, 1, 2, 2, 0, 1, 2, 2}, {0, 0, 0, 0, 1, 1, 0, 0, 2, 2, 1, 0, 2, 2, 1, 0},
        {0, 1, 2, 2, 0, 1, 2, 2, 0, 0, 1, 1, 0, 0, 0, 0}, {0, 0, 1, 2, 0, 0, 1, 2, 1, 1, 2, 2, 2, 2, 2, 2},
        {0, 1, 1, 0, 1, 2, 2, 1, 1, 2, 2, 1, 0, 1, 1, 0}, {0, 0, 0, 0, 0, 1, 1, 0, 1, 2, 2, 1, 1, 2, 2, 1},
        {0, 0, 2, 2, 1, 1, 0, 2, 1, 1, 0, 2, 0, 0, 2, 2}, {0, 1, 1, 0, 0, 1, 1, 0, 2, 0, 0, 2, 2, 2, 2, 2},
        {0, 0, 1, 1, 0, 1, 2, 2, 0, 1, 2, 2, 0, 0, 1, 1}, {0, 0, 0, 0, 2, 0, 0, 0, 2, 2, 1, 1, 2, 2, 2, 1},
        {0, 0, 0, 0, 0, 0, 0, 2, 1, 1, 2, 2, 1, 2, 2, 2}, {0, 2, 2, 2, 0, 0, 2, 2, 0, 0, 1, 2, 0, 0, 1, 1},
        {0, 0, 1, 1, 0, 0, 1, 2, 0, 0, 2, 2, 0, 2, 2, 2}, {0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0},
        {0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 0, 0, 0, 0}, {0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0},
        {0, 1, 2, 0, 2, 0, 1, 2, 1, 2, 0, 1, 0, 1, 2, 0}, {0, 0, 1, 1, 2, 2, 0, 0, 1, 1, 2, 2, 0, 0, 1, 1},
        {0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 0, 0, 0, 0, 1, 1}, {0, 1, 0, 1, 0, 1, 0, 1, 2, 2, 2, 2, 2, 2, 2, 2},
        {0, 0, 0, 0, 0, 0, 0, 0, 2, 1, 2, 1, 2, 1, 2, 1}, {0, 0, 2, 2, 1, 1, 2, 2, 0, 0, 2, 2, 1, 1, 2, 2},
        {0, 0, 2, 2, 0, 0, 1, 1, 0, 0, 2, 2, 0, 0, 1, 1}, {0, 2, 2, 0, 1, 2, 2, 1, 0, 2, 2, 0, 1, 2, 2, 1},
        {0, 1, 0, 1, 2, 2, 2, 2, 2, 2, 2, 2, 0, 1, 0, 1}, {0, 0, 0, 0, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1},
        {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 2, 2, 2, 2}, {0, 2, 2, 2, 0, 1, 1, 1, 0, 2, 2, 2, 0, 1, 1, 1},
        {0, 0, 0, 2, 1, 1, 1, 2, 0, 0, 0, 2, 1, 1, 1, 2}, {0, 0, 0, 0, 2, 1, 1, 2, 2, 1, 1, 2, 2, 1, 1, 2},
        {0, 2, 2, 2, 0, 1, 1, 1, 0, 1, 1, 1, 0, 2, 2, 2}, {0, 0, 0, 2, 1, 1, 1, 2, 1, 1, 1, 2, 0, 0, 0, 2},
        {0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 2, 2, 2, 2}, {0, 0, 0, 0, 0, 0, 0, 0, 2, 1, 1, 2, 2, 1, 1, 2},
        {0, 1, 1, 0, 0, 1, 1, 0, 2, 2, 2, 2, 2, 2, 2, 2}, {0, 0, 2, 2, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 2, 2},
        {0, 0, 2, 2, 1, 1, 2, 2, 1, 1, 2, 2, 0, 0, 2, 2}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 1, 1, 2},
        {0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 1}, {0, 2, 2, 2, 1, 2, 2, 2, 0, 2, 2, 2, 1, 2, 2, 2},
        {0, 1, 0, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2}, {0, 1, 1, 1, 2, 0, 1, 1, 2, 2, 0, 1, 2, 2, 2, 0},
    }};

    // The texel whose index drops its top bit: subset 1 of a two-subset partition.
    constexpr std::array<uint8, 64> kAnchors2 = {
        15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
        15, 2,  8,  2,  2,  8,  8,  15, 2,  8,  2,  2,  8,  8,  2,  2,
        15, 15, 6,  8,  2,  8,  15, 15, 2,  8,  2,  2,  2,  15, 15, 6,
        6,  2,  6,  8,  15, 15, 2,  2,  15, 15, 15, 15, 15, 2,  2,  15,
    };

    // The anchor texels of subsets 1 and 2 of a three-subset partition.
    constexpr std::array<uint8, 64> kAnchors3Second = {
        3,  3,  15, 15, 8,  3,  15, 15, 8,  8,  6,  6,  6,  5,  3,  3,
        3,  3,  8,  15, 3,  3,  6,  10, 5,  8,  8,  6,  8,  5,  15, 15,
        8,  15, 3,  5,  6,  10, 8,  15, 15, 3,  15, 5,  15, 15, 15, 15,
        3,  15, 5,  5,  5,  8,  5,  10, 5,  10, 8,  13, 15, 12, 3,  3,
    };
    constexpr std::array<uint8, 64> kAnchors3Third = {
        15, 8,  8,  3,  15, 15, 3,  8,  15, 15, 15, 15, 15, 15, 15, 8,
        15, 8,  15, 3,  15, 8,  15, 8,  3,  15, 6,  10, 15, 15, 10, 8,
        15, 3,  15, 10, 10, 8,  9,  10, 6,  15, 8,  15, 3,  6,  6,  8,
        15, 3,  15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3,  15, 15, 8,
    };

    // Interpolation weights out of 64, by index width.
    constexpr std::array<uint8, 4> kWeights2 = {0, 21, 43, 64};
    constexpr std::array<uint8, 8> kWeights3 = {0, 9, 18, 27, 37, 46, 55, 64};
    constexpr std::array<uint8, 16> kWeights4 = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

    // Reads the block's fields in order, lowest bit first.
    class BitReader
    {
    public:
        explicit BitReader(std::span<const uint8, kBC7BlockBytes> bits) : m_Bits(bits) {}

        uint32 Read(uint32 count)
        {
            uint32 value = 0;
            for (uint32 i = 0; i < count; ++i, ++m_Position)
                value |= static_cast<uint32>((m_Bits[m_Position >> 3] >> (m_Position & 7)) & 1u) << i;
            return value;
        }

    private:
        std::span<const uint8, kBC7BlockBytes> m_Bits;
        uint32 m_Position = 0;
    };

    // Widens a field of `bits` bits to 8 bits by repeating its top bits below it.
    uint32 Expand(uint32 value, uint32 bits)
    {
        value <<= 8 - bits;
        return value | (value >> bits);
    }

    uint32 Weight(uint32 indexBits, uint32 index)
    {
        if (indexBits == 2)
            return kWeights2[index];
        if (indexBits == 3)
            return kWeights3[index];
        return kWeights4[index];
    }

    uint32 Interpolate(uint32 e0, uint32 e1, uint32 weight)
    {
        return ((64 - weight) * e0 + weight * e1 + 32) >> 6;
    }

    uint32 SubsetOf(const ModeLayout& mode, uint32 partition, uint32 texel)
    {
        if (mode.Subsets == 2)
            return (kPartitions2[partition] >> texel) & 1u;
        if (mode.Subsets == 3)
            return kPartitions3[partition][texel];
        return 0;
    }

    bool IsAnchor(const ModeLayout& mode, uint32 partition, uint32 texel)
    {
        if (texel == 0)
            return true;
        if (mode.Subsets == 2)
            return texel == kAnchors2[partition];
        if (mode.Subsets == 3)
            return texel == kAnchors3Second[partition] || texel == kAnchors3Third[partition];
        return false;
    }
} // namespace

void DecodeBC7Block(std::span<const uint8, kBC7BlockBytes> block, std::span<uint8, kBC7BlockTexels * 4> outRgba8)
{
    uint32 modeIndex = 0;
    while (modeIndex < kModeCount && (block[0] & (1u << modeIndex)) == 0)
        ++modeIndex;
    if (modeIndex == kModeCount)
    {
        std::memset(outRgba8.data(), 0, outRgba8.size());
        return;
    }
    const ModeLayout& mode = kModes[modeIndex];
    BitReader bits(block);
    bits.Read(modeIndex + 1);
    const uint32 partition = bits.Read(mode.PartitionBits);
    const uint32 rotation = bits.Read(mode.RotationBits);
    const uint32 indexSelection = bits.Read(mode.IndexSelectionBits);

    // endpoints[e] holds R, G, B, A; subset s owns endpoints 2s and 2s + 1.
    const uint32 endpointCount = mode.Subsets * 2;
    std::array<std::array<uint32, 4>, kMaxEndpoints> endpoints{};
    for (uint32 channel = 0; channel < 3; ++channel)
        for (uint32 e = 0; e < endpointCount; ++e)
            endpoints[e][channel] = bits.Read(mode.ColorBits);
    for (uint32 e = 0; e < endpointCount; ++e)
        endpoints[e][3] = mode.AlphaBits ? bits.Read(mode.AlphaBits) : kOpaqueAlpha;

    uint32 colorBits = mode.ColorBits;
    uint32 alphaBits = mode.AlphaBits;
    if (mode.EndpointPBits || mode.SharedPBits)
    {
        std::array<uint32, kMaxEndpoints> pBits{};
        for (uint32 e = 0; e < endpointCount; ++e)
            pBits[e] = mode.EndpointPBits ? bits.Read(1) : 0;
        for (uint32 s = 0; mode.SharedPBits && s < mode.Subsets; ++s)
            pBits[2 * s] = pBits[2 * s + 1] = bits.Read(1);
        for (uint32 e = 0; e < endpointCount; ++e)
        {
            for (uint32 channel = 0; channel < 3; ++channel)
                endpoints[e][channel] = (endpoints[e][channel] << 1) | pBits[e];
            if (mode.AlphaBits)
                endpoints[e][3] = (endpoints[e][3] << 1) | pBits[e];
        }
        ++colorBits;
        if (mode.AlphaBits)
            ++alphaBits;
    }
    for (uint32 e = 0; e < endpointCount; ++e)
    {
        for (uint32 channel = 0; channel < 3; ++channel)
            endpoints[e][channel] = Expand(endpoints[e][channel], colorBits);
        if (mode.AlphaBits)
            endpoints[e][3] = Expand(endpoints[e][3], alphaBits);
    }

    // An anchor texel's index omits its top bit, which is 0.
    std::array<uint32, kTexels> primary{};
    std::array<uint32, kTexels> secondary{};
    for (uint32 texel = 0; texel < kTexels; ++texel)
        primary[texel] = bits.Read(mode.IndexBits - (IsAnchor(mode, partition, texel) ? 1 : 0));
    for (uint32 texel = 0; mode.SecondaryIndexBits && texel < kTexels; ++texel)
        secondary[texel] = bits.Read(mode.SecondaryIndexBits - (texel == 0 ? 1 : 0));

    for (uint32 texel = 0; texel < kTexels; ++texel)
    {
        const uint32 subset = SubsetOf(mode, partition, texel);
        const std::array<uint32, 4>& e0 = endpoints[2 * subset];
        const std::array<uint32, 4>& e1 = endpoints[2 * subset + 1];
        uint32 colorWeight = Weight(mode.IndexBits, primary[texel]);
        uint32 alphaWeight = colorWeight;
        if (mode.SecondaryIndexBits)
        {
            alphaWeight = Weight(mode.SecondaryIndexBits, secondary[texel]);
            if (indexSelection)
                std::swap(colorWeight, alphaWeight);
        }
        std::array<uint32, 4> texelRgba = {Interpolate(e0[0], e1[0], colorWeight),
                                           Interpolate(e0[1], e1[1], colorWeight),
                                           Interpolate(e0[2], e1[2], colorWeight),
                                           Interpolate(e0[3], e1[3], alphaWeight)};
        // Rotation 1, 2 or 3 swaps alpha with R, G or B.
        if (rotation != 0)
            std::swap(texelRgba[rotation - 1], texelRgba[3]);
        for (uint32 channel = 0; channel < 4; ++channel)
            outRgba8[texel * 4 + channel] = static_cast<uint8>(texelRgba[channel]);
    }
}

} // namespace GameEngine::BlockCompression
