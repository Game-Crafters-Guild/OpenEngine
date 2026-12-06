#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

/// The minimum corner of a planar terrain's footprint (the world position of lattice sample (0, 0)) in
/// two frames. The exact corner is for the readers that subtract in double. The 32-bit corner is the
/// one corner that every 32-bit reader takes: the tiles, the bakes, the GPU and the store keys.
class TerrainCorner
{
public:
    TerrainCorner() = default;

    /// The corner of a footprint of `sizeX` x `sizeZ` meters centered on `center`. The 32-bit corner is
    /// the 32-bit center minus half the size, in 32 bits, so it changes only when the 32-bit center does.
    TerrainCorner(const Mathematics::WorldPosition& center, float32 sizeX, float32 sizeZ)
        : m_ExactX(center.X - 0.5 * static_cast<float64>(sizeX))
        , m_ExactZ(center.Z - 0.5 * static_cast<float64>(sizeZ))
    {
        const Mathematics::Vector3 center32 = center - Mathematics::WorldPosition{};
        m_Float32X = center32.x - sizeX * 0.5f;
        m_Float32Z = center32.z - sizeZ * 0.5f;
    }

    /// The exact corner, in world meters.
    float64 ExactX() const { return m_ExactX; }
    float64 ExactZ() const { return m_ExactZ; }
    /// The 32-bit corner, in world meters.
    float32 Float32X() const { return m_Float32X; }
    float32 Float32Z() const { return m_Float32Z; }
    /// The corner in the build frame of `anchor` (WorldPosition::FrameAnchor), in meters: on an axis whose
    /// anchor is 0 the 32-bit corner, so a build near the origin keeps its bits; else the exact corner minus
    /// the anchor, rounded once.
    float32 FrameX(const Mathematics::WorldPosition& anchor) const
    {
        return anchor.X == 0.0 ? m_Float32X : static_cast<float32>(m_ExactX - anchor.X);
    }
    float32 FrameZ(const Mathematics::WorldPosition& anchor) const
    {
        return anchor.Z == 0.0 ? m_Float32Z : static_cast<float32>(m_ExactZ - anchor.Z);
    }

    bool operator==(const TerrainCorner&) const = default;

private:
    float64 m_ExactX = 0.0;
    float64 m_ExactZ = 0.0;
    float32 m_Float32X = 0.0f;
    float32 m_Float32Z = 0.0f;
};

} // namespace GameEngine::TerrainECS
