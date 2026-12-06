#pragma once

#include "Mathematics/Vector4.h"
#include "Types/Types.h"

#include <array>

// The texel arithmetic of the colour map compose (TerrainColorMap.cpp), for the compose and its tests.

namespace GameEngine::TerrainECS
{

// Composite one premultiplied writer (xyz the color times the weight, w the weight) over a premultiplied texel:
// rgb' = color + rgb x (1 - weight), a' = weight + a x (1 - weight). No division, so a texel nothing has written
// (0, 0, 0, 0) composes to a finite result.
void CompositePremultipliedOver(Mathematics::Vector4& texel, const Mathematics::Vector4& premultiplied);

// The sRGB byte of a linear value in [0, 1]: what the RGBA8_SRGB image decodes back to linear.
uint8 EncodeLinearToSrgbByte(float32 linear);

// The linear value of each sRGB byte, Detail::SRGBChannelToLinear(byte / 255), built once.
const std::array<float32, 256>& SrgbByteToLinearTable();

} // namespace GameEngine::TerrainECS
