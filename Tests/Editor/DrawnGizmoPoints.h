#pragma once

#include "Mathematics/Vector3.h"
#include "Rendering/Camera/CameraTypes.h"
#include "SceneView/SceneViewGizmos.h"
#include "Types/Color.h"

#include <cstddef>
#include <vector>

namespace GameEngine::Editor::TestStubs
{

/// One point that a view's gizmos draw, in meters from the render origin: a vertex of a line or a triangle, an end of
/// a thick line, the center of a solid marker or a point of a placed line shape.
struct DrawnGizmoPoint
{
    Mathematics::Vector3 Position;
    Color DrawnColor;
};

/// The points of `view` in the order its gizmos recorded them: the line groups, the line shapes, the triangle groups.
inline std::vector<DrawnGizmoPoint> DrawnGizmoPoints(Rendering::ViewId view)
{
    using namespace SceneTools;
    std::vector<DrawnGizmoPoint> points;
    const auto addVertices = [&points](const std::vector<float>& xyz, const Color& color)
    {
        for (std::size_t i = 0; i + 2u < xyz.size(); i += 3u)
            points.push_back({Mathematics::Vector3(xyz[i], xyz[i + 1u], xyz[i + 2u]), color});
    };
    if (const auto* lines = GetGizmoLineGroups(view))
        for (const GizmoLineGroup& group : *lines)
            addVertices(group.vertices, group.color);
    if (const auto* shapes = GetGizmoShapeGroups(view))
        for (const GizmoShapeGroup& group : *shapes)
            for (const GizmoShapeInstance& instance : group.Instances)
                for (const Mathematics::Vector3& point : group.Shape->GetLines())
                    points.push_back(
                        {Mathematics::Vector3(instance.AxisX.w, instance.AxisY.w, instance.AxisZ.w) +
                             Mathematics::Vector3(instance.AxisX.x, instance.AxisX.y, instance.AxisX.z) * point.x +
                             Mathematics::Vector3(instance.AxisY.x, instance.AxisY.y, instance.AxisY.z) * point.y +
                             Mathematics::Vector3(instance.AxisZ.x, instance.AxisZ.y, instance.AxisZ.z) * point.z,
                         instance.InstanceColor});
    if (const auto* triangles = GetGizmoTriangleGroups(view))
        for (const GizmoTriangleGroup& group : *triangles)
        {
            addVertices(group.vertices, group.color);
            for (const GizmoThickLine& line : group.ThickLines)
            {
                points.push_back({line.From, group.color});
                points.push_back({line.To, group.color});
            }
            for (const std::vector<GizmoMarker>* markers : {&group.Cubes, &group.Spheres})
                for (const GizmoMarker& marker : *markers)
                    points.push_back({marker.Center, group.color});
        }
    return points;
}

/// Clears what the gizmos of `view` recorded, as the Scene View does before it draws them.
inline void ResetDrawnGizmos(Rendering::ViewId view)
{
    SceneTools::ResetGizmoLineGroups(view);
    SceneTools::ResetGizmoTriangleGroups(view);
}

} // namespace GameEngine::Editor::TestStubs
