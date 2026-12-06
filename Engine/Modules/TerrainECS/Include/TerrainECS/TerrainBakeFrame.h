#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "TerrainECS/TerrainCorner.h"
#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

/// The frame in which a planar terrain bakes its modifiers, its base and its color map: the X and Z of FrameAnchor of
/// the exact center, and a world position x becomes float(x - anchor). With the anchor 0 the corner is the 32-bit
/// corner of TerrainCorner, so a terrain near the origin bakes in world 32 bits; else float(exact corner - anchor).
class TerrainBakeFrame
{
public:
    TerrainBakeFrame() = default;

    /// The frame of a footprint of `sizeX` x `sizeZ` meters centered on `center`.
    TerrainBakeFrame(const Mathematics::WorldPosition& center, float32 sizeX, float32 sizeZ)
    {
        const Mathematics::WorldPosition anchor = center.FrameAnchor();
        m_Anchor = Mathematics::WorldPosition{anchor.X, 0.0, anchor.Z};
        const TerrainCorner corner(center, sizeX, sizeZ);
        m_CornerX = corner.FrameX(anchor);
        m_CornerZ = corner.FrameZ(anchor);
        m_ExactCorner = Mathematics::WorldPosition{corner.ExactX(), 0.0, corner.ExactZ()};
    }

    /// The anchor: X and Z whole numbers of sectors, Y 0.
    const Mathematics::WorldPosition& Anchor() const { return m_Anchor; }
    /// The anchor in 32 bits, exact: a multiple of 1,024 m below 2^34 m. The world-anchored noise reads
    /// anchor + frame value, so with the anchor 0 it reads the frame value.
    float32 AnchorX() const { return static_cast<float32>(m_Anchor.X); }
    float32 AnchorZ() const { return static_cast<float32>(m_Anchor.Z); }
    /// The corner of the footprint (lattice sample (0, 0)) in the frame, in meters.
    float32 CornerX() const { return m_CornerX; }
    float32 CornerZ() const { return m_CornerZ; }
    /// The corner of the footprint in world meters, exact (TerrainCorner::ExactX/Z), Y 0. A modifier sample past the
    /// near band takes its position from it.
    const Mathematics::WorldPosition& ExactCorner() const { return m_ExactCorner; }

private:
    Mathematics::WorldPosition m_Anchor;
    Mathematics::WorldPosition m_ExactCorner;
    float32 m_CornerX = 0.0f;
    float32 m_CornerZ = 0.0f;
};

} // namespace GameEngine::TerrainECS
