// Scene View gizmo helpers: per-view line accumulation + GridGizmo.

#include "SceneView/SceneViewGizmos.h"

#include <algorithm>
#include <array>
#include <unordered_map>
#include <cmath>

#include "Components/Rendering/Light.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/VectorOps.h"
#include "Rendering/Common/Frustum.h"
#include "SceneView/Gizmos/GizmoUnitCircle.h"

namespace GameEngine {
namespace Editor {
namespace SceneTools {

namespace
    {
        // One view's groups for the current frame, and the groups before the last reset with cleared
        // streams. A new group takes a retired one with its streams' capacity, so a frame that draws
        // what the frame before drew allocates nothing.
        template <class Group>
        struct ViewGroups
        {
            std::vector<Group> Groups;
            std::vector<Group> RetiredGroups;
        };
        using GroupVec = ViewGroups<GizmoLineGroup>;
        // The Scene View records and packs a view's groups in SceneViewController::DeclareOverlaysRG
        // and releases them in ~SceneViewController, both on the editor frame-loop thread. The maps
        // are thread_local, so each thread that records gizmos has its own groups.
        static thread_local std::unordered_map<Rendering::ViewId, GroupVec> g_LineGroups;

        using TriangleGroupVec = ViewGroups<GizmoTriangleGroup>;
        static thread_local std::unordered_map<Rendering::ViewId, TriangleGroupVec> g_TriangleGroups;

        // A shape group stays in its view with its instances cleared: the shapes are few and static.
        static thread_local std::unordered_map<Rendering::ViewId, std::vector<GizmoShapeGroup>> g_ShapeGroups;

        using GameEngine::Mathematics::Vector2;
        using GameEngine::Mathematics::Vector3;

        void ClearStreams(GizmoLineGroup& group) { group.vertices.clear(); }

        void ClearStreams(GizmoTriangleGroup& group)
        {
            group.vertices.clear();
            group.ThickLines.clear();
            group.Cubes.clear();
            group.Spheres.clear();
        }

        // Adds an empty group to the view, with the streams of a retired group when there is one.
        template <class Group>
        Group& AddGroup(ViewGroups<Group>& view)
        {
            if (view.RetiredGroups.empty())
                return view.Groups.emplace_back();
            view.Groups.push_back(std::move(view.RetiredGroups.back()));
            view.RetiredGroups.pop_back();
            return view.Groups.back();
        }

        // Clears the view's groups and retires them in reverse, so the n-th group of the next frame
        // takes the streams of the n-th group of this frame.
        template <class Group>
        void RetireGroups(ViewGroups<Group>& view)
        {
            for (auto it = view.Groups.rbegin(); it != view.Groups.rend(); ++it)
            {
                ClearStreams(*it);
                view.RetiredGroups.push_back(std::move(*it));
            }
            view.Groups.clear();
        }

        static GizmoLineGroup& GetOrCreateGroup(Rendering::ViewId viewId,
                                                const Color& color,
                                                float thickness,
                                                GizmoDepthMode depthMode)
    {
        GroupVec& view = g_LineGroups[viewId];
        for (auto& g : view.Groups)
        {
            if (g.thickness == thickness &&
                g.depthMode == depthMode &&
                g.color == color)
            {
                return g;
            }
        }

	        GizmoLineGroup& newGroup = AddGroup(view);
	        newGroup.color = color;
	        newGroup.thickness = thickness;
	        newGroup.depthMode = depthMode;
	        return newGroup;
    }

		    static GizmoTriangleGroup& GetOrCreateTriangleGroup(Rendering::ViewId viewId,
		                                                       const Color& color,
		                                                       std::int32_t layer,
		                                                       GizmoDepthMode depthMode)
		    {
		        TriangleGroupVec& view = g_TriangleGroups[viewId];
		        for (auto& g : view.Groups)
		        {
		            if (g.layer   == layer &&
		                g.depthMode == depthMode &&
		                g.color == color)
		            {
		                return g;
		            }
		        }

		        GizmoTriangleGroup& newGroup = AddGroup(view);
		        newGroup.color = color;
		        newGroup.layer = layer;
		        newGroup.depthMode = depthMode;
		        return newGroup;
		    }

		    static GizmoShapeGroup& GetOrCreateShapeGroup(std::vector<GizmoShapeGroup>& groups,
		                                                  const GizmoLineShape& shape,
		                                                  GizmoDepthMode depthMode)
		    {
		        for (GizmoShapeGroup& group : groups)
		        {
		            if (group.Shape == &shape && group.DepthMode == depthMode)
		                return group;
		        }
		        const auto after = std::upper_bound(groups.begin(), groups.end(), shape.GetLayer(),
		                                            [](std::int32_t layer, const GizmoShapeGroup& group)
		                                            { return layer < group.Shape->GetLayer(); });
		        return *groups.insert(after, GizmoShapeGroup{.Shape = &shape, .DepthMode = depthMode});
		    }

		    // False when the box `bounds` of a shape, placed by `center` and the three axes, is outside a view plane.
		    bool IsShapeInView(std::span<const Mathematics::Vector4> planes, const Mathematics::BoundingBox& bounds,
		                       const Vector3& center, const Vector3& axisX, const Vector3& axisY, const Vector3& axisZ)
		    {
		        const Vector3 middle =
		            center + axisX * bounds.center.x + axisY * bounds.center.y + axisZ * bounds.center.z;
		        for (const Mathematics::Vector4& plane : planes)
		        {
		            const Vector3 normal(plane.x, plane.y, plane.z);
		            const float reach = std::fabs(Vector3::Dot(normal, axisX)) * bounds.halfExtents.x +
		                                std::fabs(Vector3::Dot(normal, axisY)) * bounds.halfExtents.y +
		                                std::fabs(Vector3::Dot(normal, axisZ)) * bounds.halfExtents.z;
		            if (Vector3::Dot(normal, middle) + plane.w < -reach)
		                return false;
		        }
		        return true;
		    }

        // Append positions to a group's packed xyz vertex stream. No explicit
        // reserve: resize grows geometrically, while reserve(size + N) on every
        // call would defeat that and turn the hot path into O(N^2).
        void AppendPositions(std::vector<float>& dst, const Vector3* positions, std::size_t count)
        {
            const std::size_t base = dst.size();
            dst.resize(base + count * 3u);
            float* out = dst.data() + base;
            for (std::size_t i = 0; i < count; ++i)
            {
                out[i * 3u + 0u] = positions[i].x;
                out[i * 3u + 1u] = positions[i].y;
                out[i * 3u + 2u] = positions[i].z;
            }
        }

        // Append the offsets from the render origin of `points` to a group's packed xyz vertex stream.
        void AppendPoints(std::vector<float>& dst, const GizmoPoint* points, std::size_t count)
        {
            const std::size_t base = dst.size();
            dst.resize(base + count * 3u);
            float* out = dst.data() + base;
            for (std::size_t i = 0; i < count; ++i)
            {
                const Vector3& offset = points[i].FromRenderOrigin();
                out[i * 3u + 0u] = offset.x;
                out[i * 3u + 1u] = offset.y;
                out[i * 3u + 2u] = offset.z;
            }
        }

        // Append `base + offsets[i]`, added in 32 bits, to a group's packed xyz vertex stream.
        void AppendOffsets(std::vector<float>& dst, const GizmoPoint& base, const Vector3* offsets, std::size_t count)
        {
            const std::size_t first = dst.size();
            dst.resize(first + count * 3u);
            float* out = dst.data() + first;
            const Vector3& origin = base.FromRenderOrigin();
            for (std::size_t i = 0; i < count; ++i)
            {
                out[i * 3u + 0u] = origin.x + offsets[i].x;
                out[i * 3u + 1u] = origin.y + offsets[i].y;
                out[i * 3u + 2u] = origin.z + offsets[i].z;
            }
        }

        void AppendTriangle(std::vector<Vector3>& verts, const Vector3& a, const Vector3& b, const Vector3& c)
        {
            verts.push_back(a);
            verts.push_back(b);
            verts.push_back(c);
        }

        // The 12 box triangles as corner-index triples, two for each face in the order
        // +Z, -Z, +X, -X, +Y, -Y. Box corners are in Mathematics::AABB::Corners order:
        // bit 0 of the index selects +X, bit 1 +Y and bit 2 +Z.
        constexpr std::array<std::uint8_t, 36> kBoxTriangleCorners = {
            4, 5, 7, 4, 7, 6,
            0, 3, 1, 0, 2, 3,
            1, 3, 7, 1, 7, 5,
            0, 6, 2, 0, 4, 6,
            2, 6, 7, 2, 7, 3,
            0, 5, 4, 0, 1, 5};

        std::array<Vector3, kBoxTriangleCorners.size()> BoxTriangles(const std::array<Vector3, 8>& corners)
        {
            std::array<Vector3, kBoxTriangleCorners.size()> triangles;
            for (std::size_t i = 0; i < triangles.size(); ++i)
                triangles[i] = corners[kBoxTriangleCorners[i]];
            return triangles;
        }

        // The 12 box edges as corner-index pairs in the same corner order: the
        // -Z face, the +Z face, then the edges joining them.
        constexpr std::array<std::uint8_t, 24> kBoxEdgeCorners = {
            0, 1, 1, 3, 3, 2, 2, 0,
            4, 5, 5, 7, 7, 6, 6, 4,
            0, 4, 1, 5, 3, 7, 2, 6};

        std::array<Vector3, kBoxEdgeCorners.size()> BoxEdges(const std::array<Vector3, 8>& corners)
        {
            std::array<Vector3, kBoxEdgeCorners.size()> edges;
            for (std::size_t i = 0; i < edges.size(); ++i)
                edges[i] = corners[kBoxEdgeCorners[i]];
            return edges;
        }
}

void BuildPlaneBasis(const Vector3& unitNormal, Vector3& tangent, Vector3& bitangent)
{
    // cos(8.1 degrees): past it, world up is too close to the normal to seed a stable tangent.
    constexpr float kSeedSwitchCosine = 0.99f;
    const Vector3 up = (std::fabs(Vector3::Dot(unitNormal, Vector3(0.0f, 1.0f, 0.0f))) > kSeedSwitchCosine)
                           ? Vector3(1.0f, 0.0f, 0.0f)
                           : Vector3(0.0f, 1.0f, 0.0f);
    tangent = Vector3::Cross(up, unitNormal).NormalizeOrZero();
    bitangent = Vector3::Cross(unitNormal, tangent);
}

void ResetGizmoLineGroups(Rendering::ViewId viewId)
{
    auto it = g_LineGroups.find(viewId);
    if (it != g_LineGroups.end())
    {
        RetireGroups(it->second);
    }
    const auto shapes = g_ShapeGroups.find(viewId);
    if (shapes != g_ShapeGroups.end())
    {
        for (GizmoShapeGroup& group : shapes->second)
            group.Instances.clear();
    }
}

const std::vector<GizmoShapeGroup>* GetGizmoShapeGroups(Rendering::ViewId viewId)
{
    const auto it = g_ShapeGroups.find(viewId);
    return it == g_ShapeGroups.end() ? nullptr : &it->second;
}

const std::vector<GizmoLineGroup>* GetGizmoLineGroups(Rendering::ViewId viewId)
{
    auto it = g_LineGroups.find(viewId);
    if (it == g_LineGroups.end() || it->second.Groups.empty())
    {
        return nullptr;
    }
    return &it->second.Groups;
}

		void ResetGizmoTriangleGroups(Rendering::ViewId viewId)
		{
		    auto it = g_TriangleGroups.find(viewId);
		    if (it != g_TriangleGroups.end())
		    {
		        RetireGroups(it->second);
		    }
		}

		const std::vector<GizmoTriangleGroup>* GetGizmoTriangleGroups(Rendering::ViewId viewId)
		{
		    auto it = g_TriangleGroups.find(viewId);
		    if (it == g_TriangleGroups.end() || it->second.Groups.empty())
		    {
		        return nullptr;
		    }
		    return &it->second.Groups;
		}

		void ReleaseGizmoGroups(Rendering::ViewId viewId)
		{
		    g_LineGroups.erase(viewId);
		    g_TriangleGroups.erase(viewId);
		    g_ShapeGroups.erase(viewId);
		}

		bool ProjectRayOntoLine(const GizmoRay& ray,
		                        const Vector3& lineOrigin,
		                        const Vector3& lineDirection,
		                        float& outRayT,
		                        float& outLineT,
		                        Vector3& outClosestPoint)
		{
		    const Vector3& rd = ray.direction;
		    const Vector3& ld = lineDirection;
		    const Vector3 w0 = ray.origin - lineOrigin;

		    const float a = Vector3::Dot(rd, rd);
		    const float b = Vector3::Dot(rd, ld);
		    const float c = Vector3::Dot(ld, ld);
		    const float d = Vector3::Dot(rd, w0);
		    const float e = Vector3::Dot(ld, w0);

		    const float denom = a * c - b * b;
		    if (std::fabs(denom) < 1.0e-6f)
		    {
		        return false;
		    }

		    const float invDenom = 1.0f / denom;
		    const float s = (b * e - c * d) * invDenom;
		    const float t = (a * e - b * d) * invDenom;

		    outRayT  = s;
		    outLineT = t;
		    outClosestPoint = lineOrigin + ld * t;
		    return true;
		}

GizmoRenderContext::GizmoRenderContext(Rendering::ViewId viewId,
                                       Rendering::CameraId cameraId,
                                       const Rendering::CameraData& camera,
                                       const Mathematics::WorldPosition* cameraWorldPos,
                                       const Vector3* cameraUp,
                                       ECS::World* world)
    : m_ViewId(viewId)
    , m_CameraId(cameraId)
    , m_World(world)
    , m_Camera(camera)
{
    if (cameraWorldPos)
    {
        m_CameraWorldPos = *cameraWorldPos;
        m_HasCameraWorldPos = true;
    }
    if (cameraUp)
    {
        m_CameraUp = *cameraUp;
        m_HasCameraUp = true;
    }
    Rendering::ExtractFrustumPlanes(m_Camera.viewProjRel, m_ViewPlanes.data());
}

bool GizmoRenderContext::IsInView(const GizmoPoint& center, float radius) const
{
    return !Rendering::SphereOutsidePlanes(center.FromRenderOrigin(), radius, m_ViewPlanes);
}

bool GizmoRenderContext::IsInView(const GizmoPoint& base, const Mathematics::AABB& box) const
{
    const Vector3& origin = base.FromRenderOrigin();
    return !box.IsEmpty() && Rendering::TestAabbFrustum(origin + box.min, origin + box.max, m_ViewPlanes.data());
}

bool GizmoRenderContext::IsNarrowerThan(const GizmoPoint& center, float width, float pixels) const
{
    // The pixels that one meter covers at one meter, or at any distance in an orthographic view.
    const float pixelsPerMeter = std::fabs(m_Camera.proj[1][1]) * m_ViewportHeight * 0.5f;
    if (pixelsPerMeter <= 0.0f)
        return false;
    // The distance at which the width covers `pixels` at the middle of the view.
    const float distance = width * pixelsPerMeter / pixels;
    if (m_HasOrthoHeight)
        return distance < 1.0f;
    return m_HasCameraWorldPos && distance * distance < (center - ToDrawFrame(m_CameraWorldPos)).LengthSquared();
}

GizmoPoint GizmoRenderContext::ToDrawFrame(const Mathematics::WorldPosition& position) const
{
    return GizmoPoint(Engine::Renderer::ViewRelativePoint(m_Camera, position));
}

GizmoFrame GizmoRenderContext::ToDrawFrame(const Mathematics::WorldPosition& base,
                                           const Mathematics::Matrix4x4& relativeToBase) const
{
    // The translation is the narrowed base plus the relative translation, added in 32 bits: for a relative matrix
    // with no translation it is the narrowed base, the bits of the 32-bit world matrix in sector (0,0,0).
    const Vector3 baseFromOrigin = Engine::Renderer::ViewRelativePoint(m_Camera, base);
    Mathematics::Matrix4x4 toDrawFrame = relativeToBase;
    toDrawFrame[3].x = baseFromOrigin.x + relativeToBase[3].x;
    toDrawFrame[3].y = baseFromOrigin.y + relativeToBase[3].y;
    toDrawFrame[3].z = baseFromOrigin.z + relativeToBase[3].z;
    return GizmoFrame(toDrawFrame);
}

void GizmoRenderContext::AppendLineVertices(const Vector3* vertices,
                                            std::size_t lineCount,
                                            const Color& color,
                                            float thickness)
{
    GizmoLineGroup& group = GetOrCreateGroup(m_ViewId, color, thickness, m_DepthMode);
    AppendPositions(group.vertices, vertices, lineCount * 2u);
}

void GizmoRenderContext::AppendTriangleVertices(const Vector3* vertices,
                                                std::size_t vertexCount,
                                                const Color& color)
{
    GizmoTriangleGroup& group = GetOrCreateTriangleGroup(m_ViewId, color, m_TriangleLayer, m_DepthMode);
    AppendPositions(group.vertices, vertices, vertexCount);
}

void GizmoRenderContext::DrawColoredLine(const GizmoPoint& from,
                                         const GizmoPoint& to,
                                         const Color& color,
                                         float thickness)
{
    const Vector3 endpoints[2] = {from.FromRenderOrigin(), to.FromRenderOrigin()};
    AppendLineVertices(endpoints, 1u, color, thickness);
}

void GizmoRenderContext::DrawColoredLines(const GizmoPoint* vertices,
                                          std::size_t lineCount,
                                          const Color& color,
                                          float thickness)
{
    if (!vertices || lineCount == 0u)
    {
        return;
    }

    GizmoLineGroup& group = GetOrCreateGroup(m_ViewId, color, thickness, m_DepthMode);
    AppendPoints(group.vertices, vertices, lineCount * 2u);
}

void GizmoRenderContext::DrawTriangles(const GizmoPoint* vertices,
                                       std::size_t vertexCount,
                                       const Color& color)
{
    if (!vertices || vertexCount < 3u)
    {
        return;
    }

    GizmoTriangleGroup& group = GetOrCreateTriangleGroup(m_ViewId, color, m_TriangleLayer, m_DepthMode);
    AppendPoints(group.vertices, vertices, vertexCount);
}

void GizmoRenderContext::DrawColoredLines(const GizmoPoint& base,
                                          const Vector3* offsets,
                                          std::size_t lineCount,
                                          const Color& color,
                                          float thickness)
{
    if (!offsets || lineCount == 0u)
        return;

    GizmoLineGroup& group = GetOrCreateGroup(m_ViewId, color, thickness, m_DepthMode);
    AppendOffsets(group.vertices, base, offsets, lineCount * 2u);
}

void GizmoRenderContext::DrawTriangles(const GizmoPoint& base,
                                       const Vector3* offsets,
                                       std::size_t vertexCount,
                                       const Color& color)
{
    if (!offsets || vertexCount < 3u)
        return;

    GizmoTriangleGroup& group = GetOrCreateTriangleGroup(m_ViewId, color, m_TriangleLayer, m_DepthMode);
    AppendOffsets(group.vertices, base, offsets, vertexCount);
}

void GizmoRenderContext::DrawThickLines(std::span<const GizmoThickLine> lines, const Color& color)
{
    if (lines.empty())
        return;
    std::vector<GizmoThickLine>& stream =
        GetOrCreateTriangleGroup(m_ViewId, color, m_TriangleLayer, m_DepthMode).ThickLines;
    stream.insert(stream.end(), lines.begin(), lines.end());
}

void GizmoRenderContext::DrawMarkers(GizmoMarkerShape shape, std::span<const GizmoMarker> markers, const Color& color)
{
    if (markers.empty())
        return;
    GizmoTriangleGroup& group = GetOrCreateTriangleGroup(m_ViewId, color, m_TriangleLayer, m_DepthMode);
    std::vector<GizmoMarker>& stream = shape == GizmoMarkerShape::Cube ? group.Cubes : group.Spheres;
    stream.insert(stream.end(), markers.begin(), markers.end());
}

void GizmoRenderContext::DrawLineShape(const GizmoLineShape& shape, const GizmoPoint& center, const Vector3& axisX,
                                       const Vector3& axisY, const Vector3& axisZ, const Color& color)
{
    const Vector3& position = center.FromRenderOrigin();
    if (!IsShapeInView(m_ViewPlanes, shape.GetBounds(), position, axisX, axisY, axisZ))
        return;
    if (!m_ShapeGroups)
        m_ShapeGroups = &g_ShapeGroups[m_ViewId];
    GetOrCreateShapeGroup(*m_ShapeGroups, shape, m_DepthMode)
        .Instances.push_back(GizmoShapeInstance{.AxisX = Mathematics::Vector4(axisX, position.x),
                                                .AxisY = Mathematics::Vector4(axisY, position.y),
                                                .AxisZ = Mathematics::Vector4(axisZ, position.z),
                                                .InstanceColor = color});
}

void GizmoRenderContext::DrawSolidOrientedBox(const GizmoPoint& centerPoint,
                                              const Vector3& halfExtents,
                                              const std::array<Vector3, 3>& axes,
                                              const Color& color)
{
    const Vector3& center = centerPoint.FromRenderOrigin();
    // Scale each axis by the corresponding half extent
    const Vector3 ax = axes[0] * halfExtents.x;
    const Vector3 ay = axes[1] * halfExtents.y;
    const Vector3 az = axes[2] * halfExtents.z;

    // The 8 corners of the oriented box, in AABB::Corners order.
    const std::array<Vector3, 8> v = {
        center - ax - ay - az, // 0: -x -y -z
        center + ax - ay - az, // 1: +x -y -z
        center - ax + ay - az, // 2: -x +y -z
        center + ax + ay - az, // 3: +x +y -z
        center - ax - ay + az, // 4: -x -y +z
        center + ax - ay + az, // 5: +x -y +z
        center - ax + ay + az, // 6: -x +y +z
        center + ax + ay + az  // 7: +x +y +z
    };

    const auto triangles = BoxTriangles(v);
    AppendTriangleVertices(triangles.data(), triangles.size(), color);
}

void GizmoRenderContext::DrawSolidSphere(const GizmoPoint& centerPoint,
	                                        float radius,
	                                        const Color& color)
	{
	    if (radius <= 0.0f)
	        return;

	    const Vector3& center = centerPoint.FromRenderOrigin();
	    constexpr int kLatSegments = 8;
	    constexpr int kLonSegments = 16;
	    // The polar angle runs over half of a circle in kLatSegments steps, the azimuth over a whole one.
	    const std::span<const Vector2> polar = UnitCircle(2 * kLatSegments);
	    const std::span<const Vector2> azimuth = UnitCircle(kLonSegments);

	    // Two triangles for each latitude and longitude cell fill the array.
	    std::array<Vector3, static_cast<std::size_t>(kLatSegments * kLonSegments * 6)> verts;
	    std::size_t written = 0;

	    const auto surfacePoint = [&center, radius](const Vector2& latitude, const Vector2& longitude)
	    {
	        return center + Vector3(latitude.y * longitude.x, latitude.x, latitude.y * longitude.y) * radius;
	    };

	    for (std::size_t lat = 0; lat < kLatSegments; ++lat)
	    {
	        for (std::size_t lon = 0; lon < kLonSegments; ++lon)
	        {
	            const Vector3 p0 = surfacePoint(polar[lat], azimuth[lon]);
	            const Vector3 p1 = surfacePoint(polar[lat + 1], azimuth[lon]);
	            const Vector3 p2 = surfacePoint(polar[lat + 1], azimuth[lon + 1]);
	            const Vector3 p3 = surfacePoint(polar[lat], azimuth[lon + 1]);

	            for (const Vector3& corner : {p0, p1, p2, p0, p2, p3})
	                verts[written++] = corner;
	        }
	    }

	    AppendTriangleVertices(verts.data(), verts.size(), color);
	}

	void GizmoRenderContext::DrawSolidCylinder(const GizmoPoint& startPoint,
	                                          const GizmoPoint& endPoint,
	                                          float radius,
	                                          const Color& color)
	{
	    if (radius <= 0.0f)
	        return;

	    const Vector3& start = startPoint.FromRenderOrigin();
	    const Vector3& end = endPoint.FromRenderOrigin();
	    Vector3 axis = end - start;
	    if (axis.LengthSquared() <= 0.0f)
	        return;

	    axis = axis.NormalizeOrZero();
	    Vector3 tangent;
	    Vector3 bitangent;
	    BuildPlaneBasis(axis, tangent, bitangent);

	    constexpr int kSegments = 16;
	    std::vector<Vector3> verts;
	    verts.reserve(static_cast<std::size_t>(kSegments) * 4u * 3u);
	    const std::span<const Vector2> circle = UnitCircle(kSegments);

	    for (std::size_t i = 0; i < kSegments; ++i)
	    {
	        const Vector3 dir0 = tangent * circle[i].x + bitangent * circle[i].y;
	        const Vector3 dir1 = tangent * circle[i + 1].x + bitangent * circle[i + 1].y;

	        const Vector3 p0 = start + dir0 * radius;
	        const Vector3 p1 = start + dir1 * radius;
	        const Vector3 q0 = end + dir0 * radius;
	        const Vector3 q1 = end + dir1 * radius;

	        // Side quads
	        AppendTriangle(verts, p0, q0, q1);
	        AppendTriangle(verts, p0, q1, p1);

	        // Caps
	        AppendTriangle(verts, start, p1, p0);
	        AppendTriangle(verts, end,   q0, q1);
	    }

	    AppendTriangleVertices(verts.data(), verts.size(), color);
	}

	void GizmoRenderContext::DrawSolidCone(const GizmoPoint& apexPoint,
	                                      const GizmoPoint& baseCenterPoint,
	                                      float baseRadius,
	                                      const Color& color)
	{
	    if (baseRadius <= 0.0f)
	        return;

	    const Vector3& apex = apexPoint.FromRenderOrigin();
	    const Vector3& baseCenter = baseCenterPoint.FromRenderOrigin();
	    Vector3 axis = baseCenter - apex;
	    if (axis.LengthSquared() <= 0.0f)
	        return;

	    axis = axis.NormalizeOrZero();
	    Vector3 tangent;
	    Vector3 bitangent;
	    BuildPlaneBasis(axis, tangent, bitangent);

	    constexpr int kSegments = 16;
	    std::vector<Vector3> verts;
	    verts.reserve(static_cast<std::size_t>(kSegments) * 2u * 3u);
	    const std::span<const Vector2> circle = UnitCircle(kSegments);

	    for (std::size_t i = 0; i < kSegments; ++i)
	    {
	        const Vector3 dir0 = tangent * circle[i].x + bitangent * circle[i].y;
	        const Vector3 dir1 = tangent * circle[i + 1].x + bitangent * circle[i + 1].y;

	        const Vector3 b0 = baseCenter + dir0 * baseRadius;
	        const Vector3 b1 = baseCenter + dir1 * baseRadius;

	        // Side
	        AppendTriangle(verts, apex, b0, b1);
	        // Base disc
	        AppendTriangle(verts, baseCenter, b1, b0);
	    }

	    AppendTriangleVertices(verts.data(), verts.size(), color);
	}

	void GizmoRenderContext::DrawSolidDisc(const GizmoPoint& centerPoint,
	                                      const Vector3& normal,
	                                      float radius,
	                                      const Color& color)
	{
	    if (radius <= 0.0f)
	        return;

	    const Vector3& center = centerPoint.FromRenderOrigin();
	    Vector3 tangent;
	    Vector3 bitangent;
	    BuildPlaneBasis(normal.NormalizeOrZero(), tangent, bitangent);

	    // A fan around the center, in a fixed array: the call makes no heap request.
	    constexpr int kSegments = 32;
	    const std::span<const Vector2> circle = UnitCircle(kSegments);
	    std::array<Vector3, static_cast<std::size_t>(kSegments) * 3u> verts;
	    for (std::size_t i = 0; i < kSegments; ++i)
	    {
	        verts[i * 3u] = center;
	        verts[i * 3u + 1u] = center + (tangent * circle[i].x + bitangent * circle[i].y) * radius;
	        verts[i * 3u + 2u] = center + (tangent * circle[i + 1].x + bitangent * circle[i + 1].y) * radius;
	    }

	    AppendTriangleVertices(verts.data(), verts.size(), color);
	}

	void GizmoRenderContext::DrawWireBox(const GizmoPoint& center,
	                                    const Vector3& halfExtents,
	                                    const Color& color,
	                                    float thickness)
	{
	    const auto edges =
	        BoxEdges(Mathematics::BoundingBox{center.FromRenderOrigin(), halfExtents}.ToAABB().Corners());
	    AppendLineVertices(edges.data(), edges.size() / 2u, color, thickness);
	}

	void GizmoRenderContext::DrawWireSphere(const GizmoPoint& center,
	                                       float radius,
	                                       const Color& color,
	                                       float thickness)
	{
	    if (radius <= 0.0f)
	        return;

	    DrawWireEllipsoid(*this, center, Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
	                      Vector3(0.0f, 0.0f, 1.0f), Vector3(radius, radius, radius), color, thickness);
	}

	void GizmoRenderContext::DrawWireCircle(const GizmoPoint& center,
	                                       const Vector3& normal,
	                                       float radius,
	                                       const Color& color,
	                                       float thickness)
	{
	    if (radius <= 0.0f)
	        return;

	    Vector3 tangent;
	    Vector3 bitangent;
	    BuildPlaneBasis(normal.NormalizeOrZero(), tangent, bitangent);

        DrawWireEllipse(center, tangent * radius, bitangent * radius, color, thickness);
	}

void GizmoRenderContext::DrawWireEllipse(const GizmoPoint& center,
                                        const Vector3& radiusA,
                                        const Vector3& radiusB,
                                        const Color& color,
                                        float thickness)
{
    constexpr int kSegments = 64;
    GizmoLineBatch batch(*this, color, thickness);
    DrawCircleInto(batch, center, radiusA, 1.0f, radiusB, 1.0f, kSegments);
}

void GizmoRenderContext::DrawSolidTorus(const GizmoPoint& centerPoint,
                                        const Vector3& normal,
                                        float majorRadius,
                                        float tubeRadius,
                                        const Color& color,
                                        int ringSegments,
                                        int tubeSegments,
                                        const GizmoPoint* cullTowardCameraPos)
{
    if (majorRadius <= 0.0f || tubeRadius <= 0.0f)
        return;

    const Vector3& center = centerPoint.FromRenderOrigin();
    const Vector3 n = normal.NormalizeOrZero();
    Vector3 tangent;
    Vector3 bitangent;
    BuildPlaneBasis(n, tangent, bitangent);

    // Front-facing cull: project the camera position onto the ring plane to get
    // the in-plane direction pointing toward the viewer. Ring segments whose
    // outward radial direction faces away from that direction are the occluded
    // back arc and are skipped. When the ring is viewed nearly edge-on the
    // in-plane projection degenerates, so culling is disabled and the full ring
    // is drawn.
    bool cullEnabled = false;
    Vector3 cullDir;
    if (cullTowardCameraPos)
    {
        const Vector3 toCam = cullTowardCameraPos->FromRenderOrigin() - center;
        cullDir = toCam - n * Vector3::Dot(toCam, n);
        const float cullLen = cullDir.Length();
        if (cullLen > 1.0e-4f)
        {
            cullDir = cullDir / cullLen;
            cullEnabled = true;
        }
    }
    // Keep slightly more than the exact front half so the two ends of the arc
    // land just behind the silhouette rather than cutting exactly on it.
    constexpr float kCullThreshold = -0.12f;

    std::vector<Vector3> verts;
    verts.reserve(static_cast<std::size_t>(ringSegments * tubeSegments * 6u));

    const std::span<const Vector2> ring = UnitCircle(ringSegments);
    const std::span<const Vector2> tube = UnitCircle(tubeSegments);

    // Point on the tube around ring centre `ringCenter` with outward ring
    // direction `ringDir`, at the unit circle point `tubePosition`.
    auto tubePoint = [&](const Vector3& ringCenter, const Vector3& ringDir, const Vector2& tubePosition)
    {
        return ringCenter + (ringDir * tubePosition.x + n * tubePosition.y) * tubeRadius;
    };

    for (std::size_t i = 1; i < ring.size(); ++i)
    {
        const Vector3 ringDir0 = tangent * ring[i - 1].x + bitangent * ring[i - 1].y;
        const Vector3 ringDir1 = tangent * ring[i].x + bitangent * ring[i].y;

        if (cullEnabled && Vector3::Dot(ringDir0 + ringDir1, cullDir) < kCullThreshold * 2.0f)
            continue;

        const Vector3 ringCenter0 = center + ringDir0 * majorRadius;
        const Vector3 ringCenter1 = center + ringDir1 * majorRadius;

        for (std::size_t j = 1; j < tube.size(); ++j)
        {
            const Vector3 p00 = tubePoint(ringCenter0, ringDir0, tube[j - 1]);
            const Vector3 p01 = tubePoint(ringCenter0, ringDir0, tube[j]);
            const Vector3 p10 = tubePoint(ringCenter1, ringDir1, tube[j - 1]);
            const Vector3 p11 = tubePoint(ringCenter1, ringDir1, tube[j]);

            AppendTriangle(verts, p00, p10, p11);
            AppendTriangle(verts, p00, p11, p01);
        }
    }

    AppendTriangleVertices(verts.data(), verts.size(), color);
}

void GizmoRenderContext::DrawTransformedWireBox(const GizmoFrame& frame,
                                                const Vector3& localMin,
                                                const Vector3& localMax,
                                                const Color& color,
                                                float thickness)
{
    std::array<Vector3, 8> corners = Mathematics::AABB{localMin, localMax}.Corners();
    for (Vector3& corner : corners)
        corner = frame.TransformPoint(corner).FromRenderOrigin();
    const auto edges = BoxEdges(corners);
    AppendLineVertices(edges.data(), edges.size() / 2u, color, thickness);
}

void DrawCircleInto(GizmoLineBatch& batch,
                    const GizmoPoint& center,
                    const Mathematics::Vector3& axisA, float rA,
                    const Mathematics::Vector3& axisB, float rB,
                    int segments)
{
    std::optional<GizmoPoint> previous;
    for (const Mathematics::Vector2& unitPoint : UnitCircle(segments))
    {
        const GizmoPoint point = center + axisA * (unitPoint.x * rA) + axisB * (unitPoint.y * rB);
        if (previous)
            batch.AddLine(*previous, point);
        previous = point;
    }
}

void DrawWireEllipsoid(GizmoRenderContext& context,
                       const GizmoPoint& center,
                       const Mathematics::Vector3& axisX,
                       const Mathematics::Vector3& axisY,
                       const Mathematics::Vector3& axisZ,
                       const Mathematics::Vector3& radii,
                       const Color& color,
                       float thickness,
                       int segments)
{
    GizmoLineBatch batch(context, color, thickness);
    DrawCircleInto(batch, center, axisX, radii.x, axisY, radii.y, segments);
    DrawCircleInto(batch, center, axisY, radii.y, axisZ, radii.z, segments);
    DrawCircleInto(batch, center, axisZ, radii.z, axisX, radii.x, segments);
}

void BuildBillboardBasis(const Mathematics::Vector3& cameraFromIcon,
                         Mathematics::Vector3& right,
                         Mathematics::Vector3& up)
{
    using Mathematics::Vector3;
    constexpr float kNearVerticalDot = 0.95f;

    const Vector3 toCam = cameraFromIcon.NormalizeOrZero();
    Vector3 worldUp(0.0f, 1.0f, 0.0f);
    if (std::fabs(Vector3::Dot(toCam, worldUp)) > kNearVerticalDot)
        worldUp = Vector3(1.0f, 0.0f, 0.0f);

    right = Vector3::Cross(worldUp, toCam).NormalizeOrZero();
    up = Vector3::Cross(toCam, right).NormalizeOrZero();
}

float ComputeGizmoIconWorldRadius(const Mathematics::Vector3& iconFromCamera, float orthoHeight)
{
    // Tuned by eye for typical Scene View FOVs.
    constexpr float kIconWorldFactor = 0.022f;
    constexpr float kIconMinWorld    = 0.05f;
    constexpr float kIconMaxWorld    = 1.5f;

    if (orthoHeight > 0.0f)
        return orthoHeight * kIconWorldFactor * 0.5f;

    const float dist = iconFromCamera.Length();
    return std::clamp(dist * kIconWorldFactor, kIconMinWorld, kIconMaxWorld);
}

std::optional<std::size_t> PickNearestGizmoIcon(const GizmoRay& ray,
                                                std::span<const GizmoIconPickSphere> icons)
{
    std::optional<std::size_t> nearest;
    float nearestT = 0.0f;
    for (std::size_t i = 0; i < icons.size(); ++i)
    {
        float t = 0.0f;
        if (Mathematics::IntersectRaySphere(ray, icons[i].Center, icons[i].PickRadius, t) &&
            (!nearest || t < nearestT))
        {
            nearest = i;
            nearestT = t;
        }
    }
    return nearest;
}

namespace
{

// Adds the icon of every entity with component `T` to `icons` and `entities`, its radius padded by `padding`.
template <typename T>
void CollectIconPickSpheres(ECS::World& world, const ScenePointerEvent& event, float orthoHeight, bool revealHidden,
                            const std::function<bool(ECS::EntityHandle)>& isPickable, float padding,
                            std::vector<GizmoIconPickSphere>& icons, std::vector<ECS::EntityHandle>& entities)
{
    auto query = world.Query<ECS::Read<Components::WorldTransform>, ECS::Read<T>>();
    // The reveal modifier is what makes inactive entities pickable; without it
    // the query never visits them, self-disabled or disabled by an ancestor.
    if (revealHidden)
        query.IncludeDisabled();
    query.Each([&event, orthoHeight, revealHidden, &isPickable, padding, &icons, &entities](
                   ECS::EntityHandle entity, const Components::WorldTransform& xf, const T&)
    {
        if (!revealHidden && isPickable && !isPickable(entity))
            return;
        const Mathematics::Vector3 center = xf.GetPosition() - event.Anchor;
        const float radius = ComputeGizmoIconWorldRadius(center - event.CameraOffset, orthoHeight);
        if (radius <= 0.0f)
            return;
        icons.push_back({center, radius * padding});
        entities.push_back(entity);
    });
}

} // namespace

ECS::EntityHandle PickLightOrProbeIcon(ECS::World& world, const ScenePointerEvent& event, float orthoHeight,
                                       bool revealHidden, const std::function<bool(ECS::EntityHandle)>& isPickable)
{
    // Each icon is picked through a sphere padded past its radius, so the
    // icon's outer details (light rays, probe ring) stay clickable.
    constexpr float kLightIconPadding = 1.1f;
    constexpr float kProbeIconPadding = 1.15f;
    std::vector<GizmoIconPickSphere> lightIcons;
    std::vector<ECS::EntityHandle> lightEntities;
    std::vector<GizmoIconPickSphere> probeIcons;
    std::vector<ECS::EntityHandle> probeEntities;
    CollectIconPickSpheres<Components::Light>(world, event, orthoHeight, revealHidden, isPickable, kLightIconPadding,
                                              lightIcons, lightEntities);
    CollectIconPickSpheres<Components::ReflectionProbe>(world, event, orthoHeight, revealHidden, isPickable,
                                                        kProbeIconPadding, probeIcons, probeEntities);

    if (const auto probe = PickNearestGizmoIcon(event.AnchorRay, probeIcons))
        return probeEntities[*probe];
    if (const auto light = PickNearestGizmoIcon(event.AnchorRay, lightIcons))
        return lightEntities[*light];
    return {};
}

} // namespace SceneTools
} // namespace Editor
} // namespace GameEngine
