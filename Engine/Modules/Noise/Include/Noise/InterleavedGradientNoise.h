#pragma once

#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "Types/Types.h"

namespace GameEngine::Noise
{

/// @brief Interleaved gradient noise (Jimenez 2014): a value in [0, 1) for a pixel, spread evenly over the pixels.
///
/// The CPU twin of GE_InterleavedGradientNoise in the shader include interleaved_gradient_noise.glsl: the same
/// constants in the same order. `pixel` is in pixels at the sample point, so a pixel center is (x + 0.5, y + 0.5),
/// as gl_FragCoord gives it. A device can fuse the inner multiply-add, so the two agree to within float rounding.
inline float32 InterleavedGradientNoise(Mathematics::Vector2 pixel)
{
    const float32 inner = 0.06711056f * pixel.x + 0.00583715f * pixel.y;
    return Math::Fract(52.9829189f * Math::Fract(inner));
}

} // namespace GameEngine::Noise
