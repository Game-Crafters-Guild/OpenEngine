#pragma once

#include "Mathematics/Matrix4x4.h"
#include "SceneView/Gizmos/GizmoInstances.h"
#include "SceneView/Gizmos/GizmoLineShape.h"
#include "SceneView/SceneViewGizmos.h"
#include "Types/Color.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Editor::SceneTools
{

/// What the vertex stage of a gizmo draw reads.
enum class GizmoDrawKind : std::uint8_t
{
    Vertices,   // one vertex buffer of points: lines.vert
    ThickLines, // a GizmoThickLine for each instance
    Markers,    // a GizmoMarker for each instance
    LineShape   // the points of a GizmoLineShape and a GizmoShapeInstance for each instance
};

/// One draw of the gizmo pass. The first vertex and the first instance count from the start of the upload buffer.
struct GizmoOverlayDraw
{
    GizmoDrawKind Kind = GizmoDrawKind::Vertices;
    GizmoDepthMode DepthMode = GizmoDepthMode::SceneDepth;
    GizmoMarkerShape MarkerShape = GizmoMarkerShape::Cube;
    bool IsTransparent = false;
    std::int32_t Layer = 0;
    // The place among the view's triangle draws as the gizmos recorded them.
    std::uint32_t RecordOrder = 0;
    // The mean view depth of a transparent draw's vertices, larger is farther.
    float DepthKey = 0.0f;
    std::uint32_t FirstVertex = 0;
    std::uint32_t VertexCount = 0;
    std::uint32_t FirstInstance = 0;
    std::uint32_t InstanceCount = 1;
    Color DrawColor{1.0f, 1.0f, 1.0f, 1.0f};
};

/// Packs the gizmo groups that one view recorded into one block of vertex data and the draws that read it. Construct
/// it from the groups, allocate `GetByteSize` bytes and call `Write`. The groups must not change between the two.
class GizmoOverlayStreams
{
public:
    /// The alignment of the block: every stride in it divides this value, so an offset folds into the first element.
    static constexpr std::size_t kAlignment = 256;

    explicit GizmoOverlayStreams(Rendering::ViewId viewId);

    std::size_t GetByteSize() const { return m_ByteSize; }
    std::size_t GetLineDrawCount() const { return m_LineDrawCount; }
    std::size_t GetTriangleDrawCount() const { return m_TriangleDrawCount; }

    /// Writes the vertex data to `destination` and the draws in the order the pass records them. `bufferOffset` is the
    /// offset of `destination` in its buffer, a multiple of `kAlignment`. `viewRel` sorts the transparent triangles.
    void Write(std::byte* destination, std::uint64_t bufferOffset, const Mathematics::Matrix4x4& viewRel,
               std::span<GizmoOverlayDraw> lineDraws, std::span<GizmoOverlayDraw> triangleDraws) const;

private:
    std::span<const GizmoLineGroup> m_LineGroups;
    std::span<const GizmoShapeGroup> m_ShapeGroups;
    std::span<const GizmoTriangleGroup> m_TriangleGroups;
    std::size_t m_ByteSize = 0;
    std::size_t m_LineDrawCount = 0;
    std::size_t m_TriangleDrawCount = 0;
};

} // namespace GameEngine::Editor::SceneTools
