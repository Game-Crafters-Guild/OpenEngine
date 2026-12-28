#include "Engine/Rendering/CascadeCasterOutline.h"

#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Common/Frustum.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>

#include <glm/gtc/matrix_access.hpp>

namespace GameEngine::Engine::Renderer
{
namespace
{
using Mathematics::Vector2;
using Mathematics::Vector3;
using Mathematics::Vector4;

// A cut of a convex polygon by one line adds one edge at most: the hull, then the four sides of the rectangle.
constexpr uint32_t kMaxPolygonEdges = CascadeCasterOutline::kMaxReaderPoints + 4;
// Two unit normals closer to parallel than this (the sine of their angle) do not meet.
constexpr float kParallelSine = 1.0e-6f;
// A plane with this w passes every sphere: the cull rejects a sphere only when dot(center, normal) + w < -radius.
constexpr float kAlwaysPassPlaneW = 1.0e38f;

// A convex polygon, counter-clockwise. Edge i starts at Vertices[i], runs to the next vertex and lies on Lines[i].
struct OutlinePolygon
{
    std::array<Vector2, kMaxPolygonEdges> Vertices{};
    std::array<Vector3, kMaxPolygonEdges> Lines{};
    std::array<bool, kMaxPolygonEdges> FromReaders{};
    uint32_t Count = 0;

    void Push(const Vector2& vertex, const Vector3& line, bool fromReaders)
    {
        assert(Count < kMaxPolygonEdges);
        Vertices[Count] = vertex;
        Lines[Count] = line;
        FromReaders[Count] = fromReaders;
        ++Count;
    }

    void Erase(uint32_t edge)
    {
        for (uint32_t i = edge; i + 1 < Count; ++i)
        {
            Vertices[i] = Vertices[i + 1];
            Lines[i] = Lines[i + 1];
            FromReaders[i] = FromReaders[i + 1];
        }
        --Count;
    }
};

// Positive inside `line`, in units of its unit normal.
float Side(const Vector3& line, const Vector2& point)
{
    return line.x * point.x + line.y * point.y + line.z;
}

// The point on both lines. False when they are parallel.
bool Intersect(const Vector3& a, const Vector3& b, Vector2& point)
{
    const float determinant = a.x * b.y - a.y * b.x;
    if (std::abs(determinant) < kParallelSine)
        return false;
    point = Vector2{(a.y * b.z - a.z * b.y) / determinant, (a.z * b.x - a.x * b.z) / determinant};
    return true;
}

// The hull of the points, each edge moved out by `reach`. Count 0 when the points enclose no area.
OutlinePolygon WidenedHull(std::span<const Vector2> points, float reach)
{
    assert(points.size() <= CascadeCasterOutline::kMaxReaderPoints);
    std::array<Vector2, CascadeCasterOutline::kMaxReaderPoints> sorted{};
    std::array<Vector2, 2 * CascadeCasterOutline::kMaxReaderPoints> hull{};
    const size_t pointCount = std::min<size_t>(points.size(), sorted.size());
    std::copy_n(points.begin(), pointCount, sorted.begin());
    const size_t hullCount = Mathematics::ConvexHullInto(std::span(sorted).first(pointCount), hull);
    OutlinePolygon polygon;
    if (hullCount < 3 || !(Mathematics::PolygonDoubledSignedArea(std::span(hull).first(hullCount)) > 0.0f))
        return polygon;

    std::array<Vector3, 2 * CascadeCasterOutline::kMaxReaderPoints> lines{};
    for (size_t i = 0; i < hullCount; ++i)
    {
        const Vector2& from = hull[i];
        const Vector2 along = hull[(i + 1) % hullCount] - from;
        const float length = along.Length();
        // The hull is counter-clockwise, so its inside is on the left of each edge.
        const Vector2 normal{-along.y / length, along.x / length};
        lines[i] = Vector3{normal.x, normal.y, reach - Vector2::Dot(normal, from)};
    }
    // The hull keeps no collinear points, so two neighbor edges always meet.
    for (size_t i = 0; i < hullCount; ++i)
    {
        Vector2 vertex{};
        if (!Intersect(lines[(i + hullCount - 1) % hullCount], lines[i], vertex))
            return OutlinePolygon{};
        polygon.Push(vertex, lines[i], /*fromReaders=*/true);
    }
    return polygon;
}

// The part of `polygon` inside `line` (Sutherland-Hodgman on one line). Each kept vertex keeps its edge's line; the
// vertex where an edge leaves the line starts an edge on the line.
OutlinePolygon Cut(const OutlinePolygon& polygon, const Vector3& line)
{
    OutlinePolygon kept;
    for (uint32_t i = 0; i < polygon.Count; ++i)
    {
        const Vector2& from = polygon.Vertices[i];
        const Vector2& to = polygon.Vertices[(i + 1) % polygon.Count];
        const float fromSide = Side(line, from);
        const float toSide = Side(line, to);
        if (fromSide >= 0.0f)
            kept.Push(from, polygon.Lines[i], polygon.FromReaders[i]);
        if ((fromSide >= 0.0f) != (toSide >= 0.0f))
        {
            const Vector2 crossing = from + (to - from) * (fromSide / (fromSide - toSide));
            if (fromSide >= 0.0f)
                kept.Push(crossing, line, /*fromReaders=*/false);
            else
                kept.Push(crossing, polygon.Lines[i], polygon.FromReaders[i]);
        }
    }
    return kept;
}

// Removes the edge whose removal adds the least area: its two neighbor lines then meet past it. False when no edge
// can go without opening the polygon.
bool RemoveCheapestEdge(OutlinePolygon& polygon)
{
    uint32_t cheapest = polygon.Count;
    float cheapestArea = std::numeric_limits<float>::infinity();
    Vector2 cheapestCorner{};
    for (uint32_t i = 0; i < polygon.Count; ++i)
    {
        const uint32_t previous = (i + polygon.Count - 1) % polygon.Count;
        const uint32_t next = (i + 1) % polygon.Count;
        Vector2 corner{};
        if (!Intersect(polygon.Lines[previous], polygon.Lines[next], corner) || Side(polygon.Lines[i], corner) > 0.0f)
            continue;
        const Vector2 along = polygon.Vertices[next] - polygon.Vertices[i];
        const Vector2 out = corner - polygon.Vertices[i];
        const float area = 0.5f * std::abs(along.x * out.y - along.y * out.x);
        if (area < cheapestArea)
        {
            cheapest = i;
            cheapestArea = area;
            cheapestCorner = corner;
        }
    }
    if (cheapest == polygon.Count)
        return false;
    // The corner starts the next edge, which now runs from it.
    polygon.Vertices[(cheapest + 1) % polygon.Count] = cheapestCorner;
    polygon.Erase(cheapest);
    return true;
}
} // namespace

CascadeCasterOutline BuildCascadeCasterOutline(std::span<const Vector2> readerPointsNdc, float reachNdc,
                                               const Vector4& rectNdc)
{
    OutlinePolygon polygon = WidenedHull(readerPointsNdc, reachNdc);
    const std::array<Vector3, 4> rectLines{Vector3{1.0f, 0.0f, -rectNdc.x}, Vector3{-1.0f, 0.0f, rectNdc.z},
                                           Vector3{0.0f, 1.0f, -rectNdc.y}, Vector3{0.0f, -1.0f, rectNdc.w}};
    for (const Vector3& line : rectLines)
    {
        if (polygon.Count < 3)
            return {};
        polygon = Cut(polygon, line);
    }
    if (polygon.Count < 3)
        return {};
    while (polygon.Count > CascadeCasterOutline::kMaxEdges)
    {
        if (!RemoveCheapestEdge(polygon))
            return {};
    }

    CascadeCasterOutline outline;
    for (uint32_t i = 0; i < polygon.Count; ++i)
    {
        outline.Edges[i] = polygon.Lines[i];
        if (polygon.FromReaders[i])
            outline.ReaderEdgeMask |= 1u << i;
    }
    outline.EdgeCount = polygon.Count;
    return outline;
}

bool CascadeCasterOutlineHolds(const CascadeCasterOutline& outline, std::span<const Vector2> readerPointsNdc,
                               float reachNdc, const Vector4& rectNdc, float toleranceNdc)
{
    if (outline.EdgeCount == 0)
        return true;
    // A place within the reach of the hull lies inside a line when each hull vertex lies inside it by the reach. A
    // widened hull is not tested: at a sharp corner its edges meet past the reach. Only the part of the hull within the
    // reach of the rectangle reads a place inside it.
    const std::array<Vector3, 4> rectLines{
        Vector3{1.0f, 0.0f, reachNdc - rectNdc.x}, Vector3{-1.0f, 0.0f, reachNdc + rectNdc.z},
        Vector3{0.0f, 1.0f, reachNdc - rectNdc.y}, Vector3{0.0f, -1.0f, reachNdc + rectNdc.w}};
    OutlinePolygon polygon = WidenedHull(readerPointsNdc, 0.0f);
    // Points that enclose no area are tested as they are.
    std::span<const Vector2> tested = readerPointsNdc;
    if (polygon.Count != 0)
    {
        for (const Vector3& line : rectLines)
            polygon = Cut(polygon, line);
        tested = std::span<const Vector2>(polygon.Vertices.data(), polygon.Count);
    }
    for (const Vector2& vertex : tested)
    {
        for (uint32_t edge = 0; edge < outline.EdgeCount; ++edge)
        {
            if ((outline.ReaderEdgeMask & (1u << edge)) != 0u &&
                !(Side(outline.Edges[edge], vertex) >= reachNdc - toleranceNdc))
                return false;
        }
    }
    return true;
}

void WriteCascadeCasterOutlinePlanes(const CascadeCasterOutline& outline, const Mathematics::Matrix4x4& lightVP,
                                     Vector4 planes[6])
{
    // NDC.xy of an orthographic light is (row0 . p, row1 . p) over row3 . p, so the edge a*x + b*y + c >= 0 is the
    // plane a*row0 + b*row1 + c*row3.
    const glm::mat4& m = lightVP.GetGLM();
    const glm::vec4 r0 = glm::row(m, 0);
    const glm::vec4 r1 = glm::row(m, 1);
    const glm::vec4 r3 = glm::row(m, 3);
    for (uint32_t i = 0; i < CascadeCasterOutline::kMaxEdges; ++i)
    {
        if (i >= outline.EdgeCount)
        {
            planes[i] = Vector4{1.0f, 0.0f, 0.0f, kAlwaysPassPlaneW};
            continue;
        }
        const Vector3& edge = outline.Edges[i];
        const glm::vec4 plane = edge.x * r0 + edge.y * r1 + edge.z * r3;
        const float length = std::sqrt(plane.x * plane.x + plane.y * plane.y + plane.z * plane.z);
        const float scale = length > 0.0f ? 1.0f / length : 1.0f;
        planes[i] = Vector4{plane.x * scale, plane.y * scale, plane.z * scale, plane.w * scale};
    }
}

bool OutsideCascadeCasterSides(const Vector3& center, float radius, std::span<const Vector4, 6> planes)
{
    constexpr float kClearance = 0.5f;
    constexpr size_t kSidePlanes = 4;
    return Rendering::SphereOutsidePlanes(center, radius + kClearance, planes.first<kSidePlanes>());
}

} // namespace GameEngine::Engine::Renderer
