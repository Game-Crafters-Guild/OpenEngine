#pragma once

#include "Types/Types.h"

#include <cstddef>

namespace GameEngine::TerrainECS
{

/// The texel format of a terrain zone's brush payload: a sculpt offset in world units (R32F), a paint weight
/// (R8), or a straight linear color and its weight, 0 to 1 (four floats). A zero texel changes nothing.
enum class ZonePayloadFormat : uint8
{
    SculptOffsetR32F = 0,
    PaintMaskR8 = 1,
    ColorRGBA32F = 2,
};

/// The last format a payload can carry: the decoder's bound.
inline constexpr ZonePayloadFormat kLastZonePayloadFormat = ZonePayloadFormat::ColorRGBA32F;

/// Floats per texel of a ColorRGBA32F payload: red, green, blue, weight.
inline constexpr uint32 kZonePayloadColorChannels = 4u;

/// Bytes one texel of `format` takes in memory and in the .tzone blob.
constexpr std::size_t ZonePayloadBytesPerTexel(ZonePayloadFormat format)
{
    switch (format)
    {
    case ZonePayloadFormat::SculptOffsetR32F: return sizeof(float32);
    case ZonePayloadFormat::PaintMaskR8: return sizeof(uint8);
    case ZonePayloadFormat::ColorRGBA32F: return kZonePayloadColorChannels * sizeof(float32);
    }
    return 0;
}

} // namespace GameEngine::TerrainECS
