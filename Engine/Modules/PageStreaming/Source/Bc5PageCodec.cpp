#include "Bc5PageCodec.h"

#include "BlockCompression/BC4.h"
#include "Types/Fnv1a.h"

#include <array>
#include <cassert>
#include <span>

namespace GameEngine::PageStreaming
{
namespace
{

constexpr uint32 kChannels = 2u;
constexpr uint32 kBlockValues = kPageBlockTexels * kPageBlockTexels;
constexpr uint32 kChannelBytes = BlockCompression::kBC4BlockBytes;
using ChannelBlock = std::span<uint8, kChannelBytes>;
using ConstChannelBlock = std::span<const uint8, kChannelBytes>;
static_assert(kBc5BlockBytes == kChannels * kChannelBytes);
static_assert(kBlockValues == BlockCompression::kBC4BlockValues);

} // namespace

void Bc5PageCodec::Encode(uint32 /*level*/, std::span<const uint8> samples, const PageFootprint& /*footprint*/,
                          EncodedPage& out) const
{
    const uint32 stride = PageStrideTexels(PageFieldFormat::Bc5);
    const uint32 blocks = stride / kPageBlockTexels;
    assert(samples.size() == static_cast<std::size_t>(stride) * stride * kChannels);
    out.Bytes.resize(PageStoredBytes(PageFieldFormat::Bc5, false));
    std::array<uint8, kBlockValues> values{};
    for (uint32 by = 0; by < blocks; ++by)
    {
        for (uint32 bx = 0; bx < blocks; ++bx)
        {
            uint8* block = out.Bytes.data() + (static_cast<std::size_t>(by) * blocks + bx) * kBc5BlockBytes;
            for (uint32 channel = 0; channel < kChannels; ++channel)
            {
                for (uint32 i = 0; i < kBlockValues; ++i)
                {
                    const uint32 row = by * kPageBlockTexels + i / kPageBlockTexels;
                    const uint32 column = bx * kPageBlockTexels + i % kPageBlockTexels;
                    values[i] = samples[(static_cast<std::size_t>(row) * stride + column) * kChannels + channel];
                }
                BlockCompression::EncodeBC4BlockExactEndpoints(
                    values, ChannelBlock(block + channel * kChannelBytes, kChannelBytes));
            }
        }
    }
    out.Hash = Hashing::Fnv1a64(out.Bytes.data(), out.Bytes.size());
    out.MinWord = 0;
    out.MaxWord = 0;
    out.Flags = 0;
}

void Bc5PageCodec::Decode(uint32 /*level*/, const PageIndexEntry& /*entry*/, std::span<const uint8> bytes,
                          std::span<uint8> outSamples) const
{
    const uint32 stride = PageStrideTexels(PageFieldFormat::Bc5);
    const uint32 blocks = stride / kPageBlockTexels;
    assert(bytes.size() == PageStoredBytes(PageFieldFormat::Bc5, false) &&
           outSamples.size() == static_cast<std::size_t>(stride) * stride * kChannels);
    std::array<uint8, kBlockValues> values{};
    for (uint32 by = 0; by < blocks; ++by)
    {
        for (uint32 bx = 0; bx < blocks; ++bx)
        {
            const uint8* block = bytes.data() + (static_cast<std::size_t>(by) * blocks + bx) * kBc5BlockBytes;
            for (uint32 channel = 0; channel < kChannels; ++channel)
            {
                BlockCompression::DecodeBC4Block(ConstChannelBlock(block + channel * kChannelBytes, kChannelBytes),
                                                 values);
                for (uint32 i = 0; i < kBlockValues; ++i)
                {
                    const uint32 row = by * kPageBlockTexels + i / kPageBlockTexels;
                    const uint32 column = bx * kPageBlockTexels + i % kPageBlockTexels;
                    outSamples[(static_cast<std::size_t>(row) * stride + column) * kChannels + channel] = values[i];
                }
            }
        }
    }
}

} // namespace GameEngine::PageStreaming
