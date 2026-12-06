#pragma once

#include "PageCodec.h"

namespace GameEngine::PageStreaming
{

/// The codec of Bc5 pages: BC5 blocks of 4 x 4 samples, row-major over the page's 136 x 136 samples.
/// The exact-endpoint BC4 encode gives the same block for the same 16 values, so a page's apron
/// block equals its neighbor's edge block.
class Bc5PageCodec final : public PageCodec
{
public:
    void Encode(uint32 level, std::span<const uint8> samples, const PageFootprint& footprint,
                EncodedPage& out) const override;
    void Decode(uint32 level, const PageIndexEntry& entry, std::span<const uint8> bytes,
                std::span<uint8> outSamples) const override;
};

} // namespace GameEngine::PageStreaming
