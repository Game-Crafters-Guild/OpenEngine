#pragma once

#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Types/Color.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Editor::SceneTools
{

/// A line list in shape units that the gizmo pass uploads once a frame and draws once for each `GizmoShapeInstance`, so
/// a gizmo that many entities show costs one instance for each. A gizmo keeps its shapes with static lifetime: the pass
/// groups the draws by the shape's address.
class GizmoLineShape
{
public:
    /// @param lines The end points of each line, in pairs.
    /// @param layer The shapes of a lower layer draw first, under those of a higher one.
    explicit GizmoLineShape(std::vector<Mathematics::Vector3> lines, std::int32_t layer = 0);

    std::span<const Mathematics::Vector3> GetLines() const { return m_Lines; }
    /// The box around the lines, in shape units.
    const Mathematics::BoundingBox& GetBounds() const { return m_Bounds; }
    std::int32_t GetLayer() const { return m_Layer; }

private:
    std::vector<Mathematics::Vector3> m_Lines;
    Mathematics::BoundingBox m_Bounds;
    std::int32_t m_Layer;
};

/// The place and the color of one drawn `GizmoLineShape`, with the layout that gizmo_line_shape.vert reads: each axis
/// holds the meters of one shape unit in xyz and one component of the center, from the render origin, in w.
struct GizmoShapeInstance
{
    Mathematics::Vector4 AxisX;
    Mathematics::Vector4 AxisY;
    Mathematics::Vector4 AxisZ;
    Color InstanceColor;
};
static_assert(sizeof(GizmoShapeInstance) == 64, "GizmoShapeInstance must match the instance of gizmo_line_shape.vert");

/// Appends the lines of an ellipse around `center` with the radius vectors `radiusA` and `radiusB` to `lines`.
void AppendEllipseLines(std::vector<Mathematics::Vector3>& lines, const Mathematics::Vector3& center,
                        const Mathematics::Vector3& radiusA, const Mathematics::Vector3& radiusB, int segments);

} // namespace GameEngine::Editor::SceneTools
