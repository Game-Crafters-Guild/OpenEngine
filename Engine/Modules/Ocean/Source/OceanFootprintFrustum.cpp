#include "Ocean/OceanFootprintFrustum.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Common/Frustum.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine::Ocean
{

OceanFootprintFrustum::OceanFootprintFrustum(const Mathematics::Matrix4x4& viewProj)
{
    Rendering::ExtractFrustumPlanes(viewProj, m_Planes.data());

    // The corners are the clip-space cube's, depth 0 to 1, mapped back to world space. A corner at infinity
    // (w = 0, a projection with no far plane) is a direction: the frustum reaches without bound along that
    // corner's ray, so the height is unbounded only on the side the ray points to.
    const Mathematics::Matrix4x4 inverse = Mathematics::Inverse(viewProj);
    constexpr float kMinCornerW = 1e-6f;
    m_MinY = std::numeric_limits<float>::max();
    m_MaxY = std::numeric_limits<float>::lowest();
    for (const float x : {-1.0f, 1.0f})
        for (const float y : {-1.0f, 1.0f})
            for (const float depth : {0.0f, 1.0f})
            {
                const Mathematics::Vector4 corner = inverse.Transform(Mathematics::Vector4(x, y, depth, 1.0f));
                if (std::abs(corner.w) >= kMinCornerW)
                {
                    const float worldY = corner.y / corner.w;
                    m_MinY = std::min(m_MinY, worldY);
                    m_MaxY = std::max(m_MaxY, worldY);
                    continue;
                }
                // The ray goes from the corner's point at the other depth through its point at depth 0.5. Both
                // are finite when only one plane of the projection is at infinity.
                const Mathematics::Vector4 start = inverse.Transform(Mathematics::Vector4(x, y, 1.0f - depth, 1.0f));
                const Mathematics::Vector4 middle = inverse.Transform(Mathematics::Vector4(x, y, 0.5f, 1.0f));
                const float rayY = middle.y / middle.w - start.y / start.w;
                if (rayY < 0.0f)
                    m_MinY = std::numeric_limits<float>::lowest();
                else if (rayY > 0.0f)
                    m_MaxY = std::numeric_limits<float>::max();
            }
}

bool OceanFootprintFrustum::IntersectsHorizontalBand(float minY, float maxY) const
{
    return maxY >= m_MinY && minY <= m_MaxY;
}

bool OceanFootprintFrustum::Intersects(float minX, float minY, float minZ, float maxX, float maxY,
                                       float maxZ) const
{
    return Rendering::TestAabbFrustum(Mathematics::Vector3(minX, minY, minZ),
                                      Mathematics::Vector3(maxX, maxY, maxZ), m_Planes.data());
}

bool OceanFootprintFrustum::IntersectsPolygon(std::span<const Mathematics::Vector2> pointsXZ,
                                              float minY, float maxY,
                                              float horizontalMargin) const
{
    if (pointsXZ.empty())
        return false;
    float minX = pointsXZ[0].x, maxX = pointsXZ[0].x, minZ = pointsXZ[0].y, maxZ = pointsXZ[0].y;
    for (const Mathematics::Vector2& point : pointsXZ.subspan(1))
    {
        minX = std::min(minX, point.x);
        maxX = std::max(maxX, point.x);
        minZ = std::min(minZ, point.y);
        maxZ = std::max(maxZ, point.y);
    }
    return Intersects(minX - horizontalMargin, minY, minZ - horizontalMargin,
                      maxX + horizontalMargin, maxY, maxZ + horizontalMargin);
}

} // namespace GameEngine::Ocean
