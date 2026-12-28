#pragma once

#include "Mathematics/Interpolation.h"
#include "Types/Types.h"

#include <cmath>

namespace GameEngine::Noise
{

namespace SimplexNoise2DDetail
{

// The floored modulo of shading languages, x - modulus * floor(x / modulus): never negative for a
// positive modulus.
inline float32 FlooredMod(float32 x, float32 modulus)
{
    return x - modulus * std::floor(x / modulus);
}

// The lattice hash: a permutation polynomial modulo 289.
inline float32 Permute(float32 x)
{
    return FlooredMod((x * 34.0f + 1.0f) * x, 289.0f);
}

// One simplex corner's contribution: the radial falloff to the fourth power times the dot of the
// corner's gradient (picked by `hash`) with the offset (dx, dy) from the corner.
inline float32 CornerContribution(float32 hash, float32 dx, float32 dy)
{
    float32 falloff = 0.5f - (dx * dx + dy * dy);
    falloff = falloff > 0.0f ? falloff : 0.0f;
    falloff = falloff * falloff;
    falloff = falloff * falloff;
    const float32 gradientX = 2.0f * Math::Fract(hash * 0.024390243902439f) - 1.0f;
    const float32 gradientY = std::fabs(gradientX) - 0.5f;
    const float32 gradientXCentered = gradientX - std::floor(gradientX + 0.5f);
    falloff *= 1.79284291400159f - 0.85373472095314f * (gradientXCentered * gradientXCentered + gradientY * gradientY);
    return falloff * (gradientXCentered * dx + gradientY * dy);
}

} // namespace SimplexNoise2DDetail

/// @brief 2D simplex noise over a lattice hashed modulo 289, in about [-1, 1].
///
/// A field with no axis-aligned grid pattern, for wind gusts and other flowing detail. The GPU mirror
/// is `Engine/Modules/Rendering/Shaders/Includes/wind_gust.glsl` (WindSimplexNoise2D), written in the same
/// expression order; WindTests compares the two.
inline float32 SimplexNoise2D(float32 x, float32 y)
{
    constexpr float32 kUnskew = 0.211324865405187f;  // (3 - sqrt(3)) / 6
    constexpr float32 kSkew = 0.366025403784439f;    // (sqrt(3) - 1) / 2
    constexpr float32 kFarCorner = -0.577350269189626f; // 2 * kUnskew - 1

    const float32 skew = x * kSkew + y * kSkew;
    float32 cellX = std::floor(x + skew);
    float32 cellY = std::floor(y + skew);
    const float32 unskew = cellX * kUnskew + cellY * kUnskew;
    const float32 x0 = x - cellX + unskew;
    const float32 y0 = y - cellY + unskew;

    const float32 middleX = x0 > y0 ? 1.0f : 0.0f;
    const float32 middleY = x0 > y0 ? 0.0f : 1.0f;
    const float32 x1 = x0 + kUnskew - middleX;
    const float32 y1 = y0 + kUnskew - middleY;
    const float32 x2 = x0 + kFarCorner;
    const float32 y2 = y0 + kFarCorner;

    cellX = SimplexNoise2DDetail::FlooredMod(cellX, 289.0f);
    cellY = SimplexNoise2DDetail::FlooredMod(cellY, 289.0f);
    using SimplexNoise2DDetail::Permute;
    const float32 hash0 = Permute(Permute(cellY) + cellX);
    const float32 hash1 = Permute(Permute(cellY + middleY) + cellX + middleX);
    const float32 hash2 = Permute(Permute(cellY + 1.0f) + cellX + 1.0f);

    using SimplexNoise2DDetail::CornerContribution;
    return 130.0f * (CornerContribution(hash0, x0, y0) + CornerContribution(hash1, x1, y1) +
                     CornerContribution(hash2, x2, y2));
}

} // namespace GameEngine::Noise
