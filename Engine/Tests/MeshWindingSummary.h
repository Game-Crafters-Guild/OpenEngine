#pragma once

// Triangle winding check for imported meshes: in the engine's left-handed space (+X right, +Y up,
// +Z forward, clockwise front faces), cross(p1 - p0, p2 - p0) points along the front face normal.

#include "Assets/ModelAsset.h"
#include "Mathematics/Vector3.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

namespace GameEngine::TestUtils
{

/// One quad face of a synthetic unit cube with its outward unit normal and four corners in source order.
struct UnitCubeFace
{
    Mathematics::Vector3 Normal;
    std::array<Mathematics::Vector3, 4> Corners;
};

/// Six counter-clockwise quad faces of [-1, +1]^3 in right-handed source coordinates with outward normals.
inline std::array<UnitCubeFace, 6> RightHandedUnitCubeFaces()
{
    return {{
        {Mathematics::Vector3(1.0f, 0.0f, 0.0f),
         {Mathematics::Vector3(1.0f, -1.0f, 1.0f), Mathematics::Vector3(1.0f, -1.0f, -1.0f),
          Mathematics::Vector3(1.0f, 1.0f, -1.0f), Mathematics::Vector3(1.0f, 1.0f, 1.0f)}},
        {Mathematics::Vector3(-1.0f, 0.0f, 0.0f),
         {Mathematics::Vector3(-1.0f, -1.0f, -1.0f), Mathematics::Vector3(-1.0f, -1.0f, 1.0f),
          Mathematics::Vector3(-1.0f, 1.0f, 1.0f), Mathematics::Vector3(-1.0f, 1.0f, -1.0f)}},
        {Mathematics::Vector3(0.0f, 1.0f, 0.0f),
         {Mathematics::Vector3(-1.0f, 1.0f, 1.0f), Mathematics::Vector3(1.0f, 1.0f, 1.0f),
          Mathematics::Vector3(1.0f, 1.0f, -1.0f), Mathematics::Vector3(-1.0f, 1.0f, -1.0f)}},
        {Mathematics::Vector3(0.0f, -1.0f, 0.0f),
         {Mathematics::Vector3(-1.0f, -1.0f, -1.0f), Mathematics::Vector3(1.0f, -1.0f, -1.0f),
          Mathematics::Vector3(1.0f, -1.0f, 1.0f), Mathematics::Vector3(-1.0f, -1.0f, 1.0f)}},
        {Mathematics::Vector3(0.0f, 0.0f, 1.0f),
         {Mathematics::Vector3(-1.0f, -1.0f, 1.0f), Mathematics::Vector3(1.0f, -1.0f, 1.0f),
          Mathematics::Vector3(1.0f, 1.0f, 1.0f), Mathematics::Vector3(-1.0f, 1.0f, 1.0f)}},
        {Mathematics::Vector3(0.0f, 0.0f, -1.0f),
         {Mathematics::Vector3(1.0f, -1.0f, -1.0f), Mathematics::Vector3(-1.0f, -1.0f, -1.0f),
          Mathematics::Vector3(-1.0f, 1.0f, -1.0f), Mathematics::Vector3(1.0f, 1.0f, -1.0f)}},
    }};
}

/// Winding check counts for one imported mesh.
struct MeshWindingSummary
{
    std::size_t TriangleCount = 0;
    std::size_t OutOfRangeTriangles = 0;
    std::size_t DegenerateTriangles = 0;
    std::size_t ZeroNormalCorners = 0;
    std::size_t InvertedCorners = 0;
    float MinimumCornerCosine = 1.0f;
};

/// Vertex position `vertex.Position` as a Mathematics::Vector3.
inline Mathematics::Vector3 VertexPosition(const Vertex& vertex)
{
    return Mathematics::Vector3(vertex.Position[0], vertex.Position[1], vertex.Position[2]);
}

/// Vertex normal `vertex.Normal` as a Mathematics::Vector3.
inline Mathematics::Vector3 VertexNormal(const Vertex& vertex)
{
    return Mathematics::Vector3(vertex.Normal[0], vertex.Normal[1], vertex.Normal[2]);
}

/// Front-face geometric normal of a triangle from its index order: cross(p1 - p0, p2 - p0).
inline Mathematics::Vector3 TriangleIndexOrderNormal(const Mathematics::Vector3& position0,
                                                     const Mathematics::Vector3& position1,
                                                     const Mathematics::Vector3& position2)
{
    return Mathematics::Vector3::Cross(position1 - position0, position2 - position0);
}

/// Checks every triangle `(i0, i1, i2)` of `mesh` against all three corner vertex normals.
inline MeshWindingSummary InspectMeshWinding(const Mesh& mesh)
{
    constexpr float kMinLengthSquared = 1.0e-12f;
    MeshWindingSummary summary{};
    summary.TriangleCount = mesh.Indices.size() / 3u;
    bool recordedCosine = false;

    for (std::size_t triangle = 0; triangle < summary.TriangleCount; ++triangle)
    {
        const uint32 index0 = mesh.Indices[triangle * 3u + 0u];
        const uint32 index1 = mesh.Indices[triangle * 3u + 1u];
        const uint32 index2 = mesh.Indices[triangle * 3u + 2u];
        if (index0 >= mesh.Vertices.size() || index1 >= mesh.Vertices.size() || index2 >= mesh.Vertices.size())
        {
            ++summary.OutOfRangeTriangles;
            continue;
        }

        const Vertex& vertex0 = mesh.Vertices[index0];
        const Vertex& vertex1 = mesh.Vertices[index1];
        const Vertex& vertex2 = mesh.Vertices[index2];
        const Mathematics::Vector3 faceNormal =
            TriangleIndexOrderNormal(VertexPosition(vertex0), VertexPosition(vertex1), VertexPosition(vertex2));
        const float faceLengthSquared = faceNormal.LengthSquared();
        if (!(faceLengthSquared > kMinLengthSquared))
        {
            ++summary.DegenerateTriangles;
            continue;
        }
        const float faceLength = std::sqrt(faceLengthSquared);

        const std::array<Mathematics::Vector3, 3> cornerNormals = {
            VertexNormal(vertex0),
            VertexNormal(vertex1),
            VertexNormal(vertex2),
        };
        for (const Mathematics::Vector3& cornerNormal : cornerNormals)
        {
            const float cornerLengthSquared = cornerNormal.LengthSquared();
            if (!(cornerLengthSquared > kMinLengthSquared))
            {
                ++summary.ZeroNormalCorners;
                continue;
            }
            const float facingCosine =
                Mathematics::Vector3::Dot(faceNormal, cornerNormal) / (faceLength * std::sqrt(cornerLengthSquared));
            if (!recordedCosine || facingCosine < summary.MinimumCornerCosine)
            {
                summary.MinimumCornerCosine = facingCosine;
                recordedCosine = true;
            }
            if (!(facingCosine > 0.0f))
                ++summary.InvertedCorners;
        }
    }

    return summary;
}

/// Asserts that `mesh` has non-degenerate triangles and every triangle's index-order normal agrees
/// with all three of its corner vertex normals (positive dot product).
inline MeshWindingSummary ExpectTrianglesFaceVertexNormals(const Mesh& mesh, std::string_view context)
{
    SCOPED_TRACE(std::string(context));
    EXPECT_GT(mesh.Indices.size(), 0u) << "mesh '" << mesh.Name << "' has no indices";
    EXPECT_EQ(mesh.Indices.size() % 3u, 0u) << "mesh '" << mesh.Name << "' index count is not a multiple of 3";
    const MeshWindingSummary summary = InspectMeshWinding(mesh);
    EXPECT_EQ(summary.OutOfRangeTriangles, 0u) << "mesh '" << mesh.Name << "' has out-of-range triangle indices";
    EXPECT_GT(summary.TriangleCount, summary.DegenerateTriangles)
        << "mesh '" << mesh.Name << "' has no non-degenerate triangles";
    EXPECT_EQ(summary.ZeroNormalCorners, 0u) << "mesh '" << mesh.Name << "' has corners with zero vertex normals";
    EXPECT_EQ(summary.InvertedCorners, 0u)
        << "mesh '" << mesh.Name << "' has " << summary.InvertedCorners
        << " triangle corner(s) where cross(p1 - p0, p2 - p0) opposes the vertex normal (min cosine = "
        << summary.MinimumCornerCosine << ", triangles = " << summary.TriangleCount << ")";
    EXPECT_GT(summary.MinimumCornerCosine, 0.0f) << "mesh '" << mesh.Name << "'";
    return summary;
}

/// Asserts that every triangle of an origin-centered closed mesh has both its index-order normal
/// and all three corner vertex normals pointing away from the origin (positive dot with centroid).
inline void ExpectTrianglesFaceOutwardFromOrigin(const Mesh& mesh, std::string_view context)
{
    SCOPED_TRACE(std::string(context));
    const std::size_t triangleCount = mesh.Indices.size() / 3u;
    ASSERT_GT(triangleCount, 0u) << "mesh '" << mesh.Name << "' has no triangles";
    for (std::size_t triangle = 0; triangle < triangleCount; ++triangle)
    {
        const uint32 index0 = mesh.Indices[triangle * 3u + 0u];
        const uint32 index1 = mesh.Indices[triangle * 3u + 1u];
        const uint32 index2 = mesh.Indices[triangle * 3u + 2u];
        ASSERT_LT(index0, mesh.Vertices.size());
        ASSERT_LT(index1, mesh.Vertices.size());
        ASSERT_LT(index2, mesh.Vertices.size());

        const Mathematics::Vector3 position0 = VertexPosition(mesh.Vertices[index0]);
        const Mathematics::Vector3 position1 = VertexPosition(mesh.Vertices[index1]);
        const Mathematics::Vector3 position2 = VertexPosition(mesh.Vertices[index2]);
        const Mathematics::Vector3 centroid = (position0 + position1 + position2) * (1.0f / 3.0f);
        const Mathematics::Vector3 faceNormal = TriangleIndexOrderNormal(position0, position1, position2);

        EXPECT_GT(Mathematics::Vector3::Dot(centroid, faceNormal), 0.0f)
            << "mesh '" << mesh.Name << "' triangle " << triangle << " face normal points inward";
        for (const uint32 cornerIndex : {index0, index1, index2})
        {
            EXPECT_GT(Mathematics::Vector3::Dot(centroid, VertexNormal(mesh.Vertices[cornerIndex])), 0.0f)
                << "mesh '" << mesh.Name << "' triangle " << triangle << " corner normal points inward";
        }
    }
}

} // namespace GameEngine::TestUtils
