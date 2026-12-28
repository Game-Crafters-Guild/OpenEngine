#pragma once
#include "Mathematics/Vector4.h"

namespace GameEngine::Rendering
{
// Shared std430 wind-volume record, sorted by priority, globals first at a tie, then saved ID and handle.
struct alignas(16) WindVolumeGPU
{
    // Global layers use AxisX, AxisY, AxisZ, then CenterShape xyz for east, north and height.
    Mathematics::Vector4 CenterShape{}; // xyz center; w: -1 global, -2 invalid, otherwise WindVolumeShape
    Mathematics::Vector4 AxisXExtent{};
    Mathematics::Vector4 AxisYExtent{};
    Mathematics::Vector4 AxisZExtent{};
    Mathematics::Vector4 VelocityWeight{};
    Mathematics::Vector4 Gust{}; // turbulence, padding, wavelength, blend distance or global layer count
    Mathematics::Vector4 Mode{}; // x: 0 additive, 1 override. yz: accumulated travel in gust sizes. w: seed
};
static_assert(sizeof(WindVolumeGPU) == 112);
}
