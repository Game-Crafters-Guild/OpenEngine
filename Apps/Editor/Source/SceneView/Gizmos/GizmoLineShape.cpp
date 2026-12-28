#include "SceneView/Gizmos/GizmoLineShape.h"

#include "SceneView/Gizmos/GizmoUnitCircle.h"

#include <utility>

namespace GameEngine::Editor::SceneTools
{

using Mathematics::Vector2;
using Mathematics::Vector3;

GizmoLineShape::GizmoLineShape(std::vector<Vector3> lines, std::int32_t layer)
    : m_Lines(std::move(lines))
    , m_Layer(layer)
{
    const Mathematics::AABB bounds = Mathematics::AABB::FromPoints(m_Lines);
    m_Bounds = Mathematics::BoundingBox::FromMinMax(bounds.min, bounds.max);
}

void AppendEllipseLines(std::vector<Vector3>& lines, const Vector3& center, const Vector3& radiusA,
                        const Vector3& radiusB, int segments)
{
    const std::span<const Vector2> circle = UnitCircle(segments);
    for (std::size_t i = 1; i < circle.size(); ++i)
    {
        lines.push_back(center + radiusA * circle[i - 1].x + radiusB * circle[i - 1].y);
        lines.push_back(center + radiusA * circle[i].x + radiusB * circle[i].y);
    }
}

} // namespace GameEngine::Editor::SceneTools
