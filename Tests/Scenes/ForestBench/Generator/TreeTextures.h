#pragma once

#include <cstdint>
#include <vector>

namespace GameEngine::ForestBench
{

/// A generated leaf texture: PNG bytes and the share of its pixels with alpha above 0.
struct LeafTexture
{
    std::vector<std::uint8_t> Png;
    float Coverage = 0.0f;
};

/// The opaque bark texture: 64 x 64 RGBA, vertical stripes with grain.
std::vector<std::uint8_t> MakeBarkTexturePng(std::uint64_t seed);

/// A 256 x 256 RGBA leaf cluster: leaf-shaped ellipses with alpha 255 on alpha 0. Ellipses are added
/// until at least `minimumCoverage` (0 to 1) of the pixels are covered, so the result is a little above it.
LeafTexture MakeLeafTexture(std::uint64_t seed, float minimumCoverage);

} // namespace GameEngine::ForestBench
