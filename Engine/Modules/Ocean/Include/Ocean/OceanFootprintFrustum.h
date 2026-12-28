#pragma once

#include "Mathematics/Types.h"
#include "Mathematics/Vector2.h"
#include "Types/Types.h"

#include <array>
#include <span>

namespace GameEngine::Ocean
{

/// A view frustum built once from a view-projection matrix, for
/// testing water footprints against it: the passes that light only near water
/// (the underwater portal composite, reflected caustics) declare themselves only
/// when some footprint can be on screen.
class OceanFootprintFrustum
{
public:
    explicit OceanFootprintFrustum(const Mathematics::Matrix4x4& viewProj);

    /// False only when the box lies entirely outside one frustum plane.
    bool Intersects(float minX, float minY, float minZ, float maxX, float maxY, float maxZ) const;

    /// Intersects() for the XZ bounding box of a polygon's points (world X in .x, world Z
    /// in .y), spanning [minY, maxY]; false for an empty polygon.
    bool IntersectsPolygon(std::span<const Mathematics::Vector2> pointsXZ, float minY,
                           float maxY, float horizontalMargin) const;

    /// True when the band [minY, maxY], unbounded in X and Z, reaches into the
    /// frustum: exact, since the frustum spans the heights of its eight corners.
    /// A corner at infinity (no far plane) leaves the height unbounded on the side its ray points to.
    bool IntersectsHorizontalBand(float minY, float maxY) const;

private:
    std::array<Mathematics::Vector4, 6> m_Planes{};
    float m_MinY = 0.0f;
    float m_MaxY = 0.0f;
};

} // namespace GameEngine::Ocean
