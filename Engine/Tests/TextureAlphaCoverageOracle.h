#pragma once

#include "Assets/TextureCook.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace GameEngine::TestOracle
{

/// The share of bilinear samples of `level` (tightly packed RGBA8) whose alpha reaches `cutoff`:
/// four samples per texel, a quarter texel from its center, with wrap addressing. It recomputes
/// from the pixels what the cook's coverage-preserving mips keep, apart from the cook's code.
inline double SampledAlphaCoverage(const TextureCookMipLevel& level, float cutoff)
{
    const long width = static_cast<long>(level.Width), height = static_cast<long>(level.Height);
    const auto alphaAt = [&level, width, height](long column, long row) {
        const long x = ((column % width) + width) % width, y = ((row % height) + height) % height;
        return static_cast<double>(level.Bytes[(static_cast<std::size_t>(y) * level.Width + x) * 4 + 3]);
    };
    std::size_t passing = 0, samples = 0;
    for (long y = 0; y < height; ++y)
        for (long x = 0; x < width; ++x)
            for (const double offsetY : {-0.25, 0.25})
                for (const double offsetX : {-0.25, 0.25})
                {
                    // Texel space with centers at integers: the sample lies between this texel and
                    // the neighbor on the side of the offset.
                    const double u = x + offsetX, v = y + offsetY;
                    const long x0 = static_cast<long>(std::floor(u)), y0 = static_cast<long>(std::floor(v));
                    const double tx = u - x0, ty = v - y0;
                    const double top = alphaAt(x0, y0) * (1 - tx) + alphaAt(x0 + 1, y0) * tx;
                    const double bottom = alphaAt(x0, y0 + 1) * (1 - tx) + alphaAt(x0 + 1, y0 + 1) * tx;
                    const double alpha = top * (1 - ty) + bottom * ty;
                    passing += alpha * 16.0 >= static_cast<double>(cutoff) * 255.0 * 16.0 - 1e-9 ? 1 : 0;
                    ++samples;
                }
    return samples ? static_cast<double>(passing) / static_cast<double>(samples) : 0.0;
}

/// The bilinear alpha of `level` (tightly packed RGBA8) at UV (`u`, `v`), in [0, 1], with wrap addressing.
inline double BilinearAlpha(const TextureCookMipLevel& level, double u, double v)
{
    const long width = static_cast<long>(level.Width), height = static_cast<long>(level.Height);
    const auto alphaAt = [&level, width, height](long column, long row) {
        const long x = ((column % width) + width) % width, y = ((row % height) + height) % height;
        return level.Bytes[(static_cast<std::size_t>(y) * level.Width + x) * 4 + 3] / 255.0;
    };
    const double x = u * width - 0.5, y = v * height - 0.5;
    const long x0 = static_cast<long>(std::floor(x)), y0 = static_cast<long>(std::floor(y));
    const double tx = x - x0, ty = y - y0;
    const double top = alphaAt(x0, y0) * (1 - tx) + alphaAt(x0 + 1, y0) * tx;
    const double bottom = alphaAt(x0, y0 + 1) * (1 - tx) + alphaAt(x0 + 1, y0 + 1) * tx;
    return top * (1 - ty) + bottom * ty;
}

/// The share of a fixed, jittered grid of UV samples whose alpha reaches `cutoff` when a sampler with
/// linear mip filtering and wrap addressing reads `chain` at `lod`. The sampler clamps `lod` to the
/// last level of the chain, so a chain that ends early holds its last level at every larger LOD.
inline double TrilinearAlphaCoverage(const std::vector<TextureCookMipLevel>& chain, double lod, float cutoff)
{
    constexpr int kGrid = 256;
    // Each sample moves by up to kJitter of a grid cell, by a sine of the other axis's index, so
    // the grid does not align with the texel grid of any level.
    constexpr double kJitter = 0.37;
    constexpr double kJitterFrequencyU = 12.9898, kJitterFrequencyV = 78.233;
    const double last = static_cast<double>(chain.size() - 1);
    const double clamped = std::clamp(lod, 0.0, last);
    const std::size_t low = static_cast<std::size_t>(std::floor(clamped));
    const std::size_t high = std::min(low + 1, chain.size() - 1);
    const double blend = clamped - static_cast<double>(low);
    std::size_t passing = 0;
    for (int row = 0; row < kGrid; ++row)
        for (int column = 0; column < kGrid; ++column)
        {
            const double u = (column + 0.5 + kJitter * std::sin(row * kJitterFrequencyU)) / kGrid;
            const double v = (row + 0.5 + kJitter * std::cos(column * kJitterFrequencyV)) / kGrid;
            const double alpha = BilinearAlpha(chain[low], u, v) * (1 - blend) + BilinearAlpha(chain[high], u, v) * blend;
            passing += alpha >= static_cast<double>(cutoff) ? 1 : 0;
        }
    return static_cast<double>(passing) / (static_cast<double>(kGrid) * kGrid);
}

/// `level` with every alpha byte scaled by `scale`: round(alpha x scale), clamped to 255.
inline TextureCookMipLevel ScaleAlpha(TextureCookMipLevel level, double scale)
{
    for (std::size_t b = 3; b < level.Bytes.size(); b += 4)
        level.Bytes[b] = static_cast<std::uint8_t>(std::min(255.0, std::floor(level.Bytes[b] * scale + 0.5)));
    return level;
}

/// One scale in [0, 255] for each distinct scaled level of `level`. A scaled byte changes only
/// where alpha x scale crosses k + 0.5, so one scale between each pair of such crossings stands
/// for all scales between them. Meant for levels of a few texels.
inline std::vector<double> DistinctAlphaScales(const TextureCookMipLevel& level)
{
    constexpr double kMaxScale = 255.0;
    std::vector<double> crossings{0.0, kMaxScale};
    std::array<bool, 256> present{};
    for (std::size_t i = 3; i < level.Bytes.size(); i += 4)
        present[level.Bytes[i]] = true;
    for (int alpha = 1; alpha < 256; ++alpha)
        if (present[alpha])
            for (int code = 1; code < 256; ++code)
                if (const double scale = (code - 0.5) / alpha; scale < kMaxScale)
                    crossings.push_back(scale);
    std::sort(crossings.begin(), crossings.end());
    crossings.erase(std::unique(crossings.begin(), crossings.end()), crossings.end());
    std::vector<double> scales;
    for (std::size_t i = 0; i < crossings.size(); ++i)
        scales.push_back(i + 1 < crossings.size() ? 0.5 * (crossings[i] + crossings[i + 1]) : kMaxScale);
    return scales;
}

/// The sampled coverage nearest `target` that one uniform alpha scale in [0, 255] can give `level`,
/// a tie to the lower one. The scan reads every distinct scaled level, which makes it exact.
inline double NearestReachableCoverage(const TextureCookMipLevel& level, float cutoff, double target)
{
    // Scale 0 makes every alpha 0: no sample passes a cutoff above 0.
    double nearest = cutoff > 0.0f ? 0.0 : 1.0;
    for (const double scale : DistinctAlphaScales(level))
    {
        const double coverage = SampledAlphaCoverage(ScaleAlpha(level, scale), cutoff);
        const double distance = std::abs(coverage - target), best = std::abs(nearest - target);
        if (distance < best || (distance == best && coverage < nearest))
            nearest = coverage;
    }
    return nearest;
}

/// The scales, one for each distinct scaled level, that give `level` the sampled coverage `coverage`.
inline std::vector<double> ScalesGivingCoverage(const TextureCookMipLevel& level, float cutoff, double coverage)
{
    std::vector<double> scales;
    for (const double scale : DistinctAlphaScales(level))
        if (SampledAlphaCoverage(ScaleAlpha(level, scale), cutoff) == coverage)
            scales.push_back(scale);
    return scales;
}

} // namespace GameEngine::TestOracle
