#include "SceneView/Gizmos/GizmoOverlayStreams.h"

#include "Mathematics/Vector4.h"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace GameEngine::Editor::SceneTools
{

using Mathematics::Matrix4x4;
using Mathematics::Vector3;
using Mathematics::Vector4;

namespace
{

// A point in the block: xyz and a pad, because a stride must divide GizmoOverlayStreams::kAlignment.
constexpr std::size_t kPointStride = sizeof(Vector4);
constexpr std::size_t kFloatsPerGroupPoint = 3;
constexpr std::uint32_t kPointsPerLine = 2;
constexpr std::uint32_t kPointsPerTriangle = 3;
constexpr std::uint32_t kThickLineVertices = 6;
// gizmo_marker.vert generates this many vertices for each shape.
constexpr std::uint32_t kGizmoCubeMarkerVertices = 36;
constexpr std::uint32_t kGizmoSphereMarkerVertices = 8 * 16 * 6;
// A color under this alpha draws after the opaque ones, back to front.
constexpr float kOpaqueAlpha = 0.999f;

static_assert(GizmoOverlayStreams::kAlignment % sizeof(GizmoThickLine) == 0 &&
              GizmoOverlayStreams::kAlignment % sizeof(GizmoMarker) == 0 &&
              GizmoOverlayStreams::kAlignment % sizeof(GizmoShapeInstance) == 0 &&
              GizmoOverlayStreams::kAlignment % kPointStride == 0);

// Hands out the block's bytes in order: the constructor counts with it and Write places with it, so both agree.
class BlockCursor
{
public:
    // The offset of `count` elements of `stride` bytes, aligned to the stride.
    std::size_t Take(std::size_t count, std::size_t stride)
    {
        const std::size_t offset = (m_Bytes + stride - 1u) / stride * stride;
        m_Bytes = offset + count * stride;
        return offset;
    }

    std::size_t GetBytes() const { return m_Bytes; }

private:
    std::size_t m_Bytes = 0;
};

std::uint32_t PointCount(const std::vector<float>& vertices)
{
    return static_cast<std::uint32_t>(vertices.size() / kFloatsPerGroupPoint);
}

void WritePoints(std::byte* destination, const float* points, std::size_t count)
{
    auto* row = reinterpret_cast<float*>(destination);
    for (std::size_t i = 0; i < count; ++i)
    {
        row[0] = points[0];
        row[1] = points[1];
        row[2] = points[2];
        row[3] = 0.0f;
        row += sizeof(Vector4) / sizeof(float);
        points += kFloatsPerGroupPoint;
    }
}

float ViewDepth(const Matrix4x4& viewRel, const Vector3& point)
{
    return viewRel[0][2] * point.x + viewRel[1][2] * point.y + viewRel[2][2] * point.z + viewRel[3][2];
}

// The mean view depth of every vertex that the draws of `group` make.
float MeanViewDepth(const GizmoTriangleGroup& group, const Matrix4x4& viewRel)
{
    double sum = 0.0;
    double count = 0.0;
    for (std::size_t i = 0; i + 2u < group.vertices.size(); i += kFloatsPerGroupPoint)
        sum += static_cast<double>(
            ViewDepth(viewRel, Vector3(group.vertices[i], group.vertices[i + 1], group.vertices[i + 2])));
    count += static_cast<double>(PointCount(group.vertices));
    // The six vertices of a thick line's quad have their mean on the line's midpoint.
    for (const GizmoThickLine& line : group.ThickLines)
        sum += static_cast<double>(ViewDepth(viewRel, (line.From + line.To) * 0.5f)) * kThickLineVertices;
    count += static_cast<double>(group.ThickLines.size()) * kThickLineVertices;
    for (const GizmoMarker& marker : group.Cubes)
        sum += static_cast<double>(ViewDepth(viewRel, marker.Center)) * kGizmoCubeMarkerVertices;
    count += static_cast<double>(group.Cubes.size()) * kGizmoCubeMarkerVertices;
    for (const GizmoMarker& marker : group.Spheres)
        sum += static_cast<double>(ViewDepth(viewRel, marker.Center)) * kGizmoSphereMarkerVertices;
    count += static_cast<double>(group.Spheres.size()) * kGizmoSphereMarkerVertices;
    return count > 0.0 ? static_cast<float>(sum / count) : 0.0f;
}

// The order of the triangle draws: by layer, the opaque ones of a layer in the order they were recorded, then the
// transparent ones back to front.
bool DrawsBefore(const GizmoOverlayDraw& a, const GizmoOverlayDraw& b)
{
    if (a.Layer != b.Layer)
        return a.Layer < b.Layer;
    if (a.IsTransparent != b.IsTransparent)
        return !a.IsTransparent;
    if (a.IsTransparent && a.DepthKey != b.DepthKey)
        return a.DepthKey > b.DepthKey;
    return a.RecordOrder < b.RecordOrder;
}

// Places the instances of one group's stream after `cursor` and returns the draw that reads them.
template <class Instance>
GizmoOverlayDraw WriteInstances(BlockCursor& cursor, std::byte* destination, std::uint64_t bufferOffset,
                                const std::vector<Instance>& instances)
{
    const std::size_t offset = cursor.Take(instances.size(), sizeof(Instance));
    std::memcpy(destination + offset, instances.data(), instances.size() * sizeof(Instance));
    GizmoOverlayDraw draw;
    draw.FirstInstance = static_cast<std::uint32_t>((bufferOffset + offset) / sizeof(Instance));
    draw.InstanceCount = static_cast<std::uint32_t>(instances.size());
    return draw;
}

// Places `count` points after `cursor` and returns the draw that reads them.
GizmoOverlayDraw WritePointDraw(BlockCursor& cursor, std::byte* destination, std::uint64_t bufferOffset,
                                const float* points, std::size_t count)
{
    const std::size_t offset = cursor.Take(count, kPointStride);
    WritePoints(destination + offset, points, count);
    GizmoOverlayDraw draw;
    draw.FirstVertex = static_cast<std::uint32_t>((bufferOffset + offset) / kPointStride);
    draw.VertexCount = static_cast<std::uint32_t>(count);
    return draw;
}

template <class Group>
std::span<const Group> SpanOf(const std::vector<Group>* groups)
{
    return groups ? std::span<const Group>(*groups) : std::span<const Group>();
}

} // namespace

GizmoOverlayStreams::GizmoOverlayStreams(Rendering::ViewId viewId)
    : m_LineGroups(SpanOf(GetGizmoLineGroups(viewId)))
    , m_ShapeGroups(SpanOf(GetGizmoShapeGroups(viewId)))
    , m_TriangleGroups(SpanOf(GetGizmoTriangleGroups(viewId)))
{
    BlockCursor cursor;
    for (const GizmoShapeGroup& group : m_ShapeGroups)
    {
        if (group.Instances.empty())
            continue;
        cursor.Take(group.Shape->GetLines().size(), kPointStride);
        cursor.Take(group.Instances.size(), sizeof(GizmoShapeInstance));
        ++m_LineDrawCount;
    }
    for (const GizmoLineGroup& group : m_LineGroups)
    {
        if (PointCount(group.vertices) < kPointsPerLine)
            continue;
        cursor.Take(PointCount(group.vertices), kPointStride);
        ++m_LineDrawCount;
    }
    for (const GizmoTriangleGroup& group : m_TriangleGroups)
    {
        if (PointCount(group.vertices) >= kPointsPerTriangle)
        {
            cursor.Take(PointCount(group.vertices), kPointStride);
            ++m_TriangleDrawCount;
        }
        if (!group.ThickLines.empty())
        {
            cursor.Take(group.ThickLines.size(), sizeof(GizmoThickLine));
            ++m_TriangleDrawCount;
        }
        for (const std::vector<GizmoMarker>* markers : {&group.Cubes, &group.Spheres})
        {
            if (markers->empty())
                continue;
            cursor.Take(markers->size(), sizeof(GizmoMarker));
            ++m_TriangleDrawCount;
        }
    }
    m_ByteSize = cursor.GetBytes();
}

void GizmoOverlayStreams::Write(std::byte* destination, std::uint64_t bufferOffset, const Matrix4x4& viewRel,
                                std::span<GizmoOverlayDraw> lineDraws, std::span<GizmoOverlayDraw> triangleDraws) const
{
    assert(bufferOffset % kAlignment == 0u);
    assert(lineDraws.size() == m_LineDrawCount && triangleDraws.size() == m_TriangleDrawCount);
    BlockCursor cursor;
    std::size_t lineDrawCount = 0;
    for (const GizmoShapeGroup& group : m_ShapeGroups)
    {
        if (group.Instances.empty())
            continue;
        const std::span<const Vector3> lines = group.Shape->GetLines();
        const GizmoOverlayDraw points = WritePointDraw(cursor, destination, bufferOffset, &lines.data()->x, lines.size());
        GizmoOverlayDraw draw = WriteInstances(cursor, destination, bufferOffset, group.Instances);
        draw.Kind = GizmoDrawKind::LineShape;
        draw.DepthMode = group.DepthMode;
        draw.FirstVertex = points.FirstVertex;
        draw.VertexCount = points.VertexCount;
        lineDraws[lineDrawCount++] = draw;
    }
    for (const GizmoLineGroup& group : m_LineGroups)
    {
        const std::uint32_t count = PointCount(group.vertices);
        if (count < kPointsPerLine)
            continue;
        GizmoOverlayDraw draw = WritePointDraw(cursor, destination, bufferOffset, group.vertices.data(), count);
        draw.DepthMode = group.depthMode;
        draw.DrawColor = group.color;
        lineDraws[lineDrawCount++] = draw;
    }

    std::size_t triangleDrawCount = 0;
    for (const GizmoTriangleGroup& group : m_TriangleGroups)
    {
        const std::size_t firstDraw = triangleDrawCount;
        const std::uint32_t count = PointCount(group.vertices);
        if (count >= kPointsPerTriangle)
            triangleDraws[triangleDrawCount++] =
                WritePointDraw(cursor, destination, bufferOffset, group.vertices.data(), count);
        if (!group.ThickLines.empty())
        {
            GizmoOverlayDraw& draw = triangleDraws[triangleDrawCount++];
            draw = WriteInstances(cursor, destination, bufferOffset, group.ThickLines);
            draw.Kind = GizmoDrawKind::ThickLines;
            draw.VertexCount = kThickLineVertices;
        }
        for (const GizmoMarkerShape shape : {GizmoMarkerShape::Cube, GizmoMarkerShape::Sphere})
        {
            const std::vector<GizmoMarker>& markers = shape == GizmoMarkerShape::Cube ? group.Cubes : group.Spheres;
            if (markers.empty())
                continue;
            GizmoOverlayDraw& draw = triangleDraws[triangleDrawCount++];
            draw = WriteInstances(cursor, destination, bufferOffset, markers);
            draw.Kind = GizmoDrawKind::Markers;
            draw.MarkerShape = shape;
            draw.VertexCount =
                shape == GizmoMarkerShape::Cube ? kGizmoCubeMarkerVertices : kGizmoSphereMarkerVertices;
        }

        const bool isTransparent = group.color.a < kOpaqueAlpha;
        const float depthKey =
            isTransparent && triangleDrawCount > firstDraw ? MeanViewDepth(group, viewRel) : 0.0f;
        for (std::size_t i = firstDraw; i < triangleDrawCount; ++i)
        {
            GizmoOverlayDraw& draw = triangleDraws[i];
            draw.RecordOrder = static_cast<std::uint32_t>(i);
            draw.DepthMode = group.depthMode;
            draw.DrawColor = group.color;
            draw.Layer = group.layer;
            draw.IsTransparent = isTransparent;
            draw.DepthKey = depthKey;
        }
    }
    assert(cursor.GetBytes() == m_ByteSize);
    std::sort(triangleDraws.begin(), triangleDraws.end(), DrawsBefore);
}

} // namespace GameEngine::Editor::SceneTools
