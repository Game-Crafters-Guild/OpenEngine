#include "Assets/ModelAsset.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3.h"
#include "MeshTriangleTree.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>

using namespace GameEngine;
using Mathematics::Vector3;

namespace {

struct StripMesh {
    Mesh Geometry;
    Vector<uint32> PartOfVertex;
};

void AppendVertex(StripMesh& strips, const Vector3& position, uint32 part) {
    Vertex vertex{};
    vertex.Position[0] = position.x;
    vertex.Position[1] = position.y;
    vertex.Position[2] = position.z;
    strips.Geometry.Vertices.push_back(vertex);
    strips.PartOfVertex.push_back(part);
}

constexpr uint32 kSegments = 8;
constexpr float kStripWidth = 0.004f;
constexpr float kStripGap = 0.01f;

// A strand of hair: a narrow strip of `kSegments` quads, 20 cm long, from `root` down.
void AppendStrip(StripMesh& strips, const Vector3& root, uint32 part) {
    const uint32 first = static_cast<uint32>(strips.Geometry.Vertices.size());
    for (uint32 ring = 0; ring <= kSegments; ++ring) {
        const Vector3 left = root + Vector3(0.0f, -0.025f * static_cast<float>(ring), 0.0f);
        AppendVertex(strips, left, part);
        AppendVertex(strips, left + Vector3(kStripWidth, 0.0f, 0.0f), part);
    }
    for (uint32 segment = 0; segment < kSegments; ++segment) {
        const uint32 corner = first + 2 * segment;
        for (const uint32 offset : {0u, 1u, 2u, 1u, 3u, 2u})
            strips.Geometry.Indices.push_back(corner + offset);
    }
}

// `rows` times `rows` loose strips, `kStripGap` apart, and one triangle 50 m away. The box of the mesh is so large that
// all strips lie in one 64th of it.
StripMesh MakeStripsWithAFarTriangle(uint32 rows) {
    StripMesh strips;
    for (uint32 row = 0; row < rows; ++row)
        for (uint32 column = 0; column < rows; ++column)
            AppendStrip(strips,
                        {kStripGap * static_cast<float>(column), 1.7f, kStripGap * static_cast<float>(row)},
                        row * rows + column);
    const uint32 first = static_cast<uint32>(strips.Geometry.Vertices.size());
    for (const Vector3& corner : {Vector3{50.0f, 0.0f, 0.0f}, Vector3{50.1f, 0.0f, 0.0f}, Vector3{50.0f, 0.1f, 0.0f}})
        AppendVertex(strips, corner, rows * rows);
    for (uint32 corner = 0; corner < 3; ++corner)
        strips.Geometry.Indices.push_back(first + corner);
    return strips;
}

Vector3 PositionOf(const Mesh& mesh, uint32 vertex) {
    const Vertex& source = mesh.Vertices[vertex];
    return {source.Position[0], source.Position[1], source.Position[2]};
}

float DistanceSquaredTo(const Mesh& mesh, size_t first, const Vector3& point) {
    const Vector3 nearest = Mathematics::ClosestPointOnTriangle(point, PositionOf(mesh, mesh.Indices[first]),
                                                                PositionOf(mesh, mesh.Indices[first + 1]),
                                                                PositionOf(mesh, mesh.Indices[first + 2]));
    return (nearest - point).LengthSquared();
}

// The answers of a search over all triangles.
float NearestDistanceSquaredOfAll(const Mesh& mesh, const Vector3& point) {
    float nearest = std::numeric_limits<float>::max();
    for (size_t first = 0; first < mesh.Indices.size(); first += 3)
        nearest = std::min(nearest, DistanceSquaredTo(mesh, first, point));
    return nearest;
}

bool TouchesAnyTriangleOfAnotherPart(const StripMesh& strips, const Vector3& point, uint32 part, float distance) {
    const Mesh& mesh = strips.Geometry;
    for (size_t first = 0; first < mesh.Indices.size(); first += 3)
        if (strips.PartOfVertex[mesh.Indices[first]] != part &&
            DistanceSquaredTo(mesh, first, point) <= distance * distance)
            return true;
    return false;
}

// The points lie on the strips, between them and far from all of them, so the last triangle is often a bad first guess.
Vector<Vector3> PointsAroundTheStrips() {
    Vector<Vector3> points;
    for (uint32 index = 0; index < 400; ++index) {
        const float step = static_cast<float>(index);
        points.push_back({0.013f * static_cast<float>(index * 7u % 11u), 1.75f - 0.0007f * step,
                          0.0171f * static_cast<float>(index * 5u % 13u)});
    }
    points.push_back({49.0f, 0.0f, 0.0f});
    points.push_back({-3.0f, 4.0f, 9.0f});
    points.push_back({0.0f, 1.7f, 0.0f});
    return points;
}

} // namespace

TEST(MeshTriangleTree, APointTouchesAnotherPartUpToTheDistanceAndNeverItsOwn) {
    StripMesh strips;
    AppendStrip(strips, {0.0f, 0.0f, 0.0f}, 0u);
    AppendStrip(strips, {0.0f, 0.0f, 0.5f}, 1u);
    MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
    const Vector3 onFirst(0.0f, 0.0f, 0.0f);
    EXPECT_FALSE(triangles.TouchesAnotherPart(onFirst, strips.PartOfVertex, 0u, 0.49f)) << "only its own part is near";
    EXPECT_TRUE(triangles.TouchesAnotherPart(onFirst, strips.PartOfVertex, 0u, 0.5f));
    EXPECT_TRUE(triangles.TouchesAnotherPart(onFirst, strips.PartOfVertex, 1u, 0.0f));
    EXPECT_FALSE(triangles.TouchesAnotherPart(onFirst, strips.PartOfVertex, 0u, 0.49f))
        << "the triangle of the last answer is not near enough";
}

TEST(MeshTriangleTree, NoTriangleIsNearInAMeshWithoutTriangles) {
    const StripMesh strips;
    MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
    EXPECT_FALSE(triangles.TouchesAnotherPart({0.0f, 0.0f, 0.0f}, strips.PartOfVertex, 0u, 1.0f));
    EXPECT_EQ(triangles.NearestDistanceSquared({0.0f, 0.0f, 0.0f}, 1.0f), std::numeric_limits<float>::max());
}

TEST(MeshTriangleTree, NoTriangleIsNearWhereNoIndexNamesTheVertices) {
    StripMesh strips;
    AppendStrip(strips, {0.0f, 0.0f, 0.0f}, 0u);
    strips.Geometry.Indices.clear();
    MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
    EXPECT_FALSE(triangles.TouchesAnotherPart({0.0f, 0.0f, 0.0f}, strips.PartOfVertex, 1u, 1.0f));
    EXPECT_EQ(triangles.NearestDistanceSquared({0.0f, 0.0f, 0.0f}, 0.0f), std::numeric_limits<float>::max());
}

TEST(MeshTriangleTree, APointTouchesTheSamePartsAsInASearchOverAllTriangles) {
    const StripMesh strips = MakeStripsWithAFarTriangle(8);
    MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
    uint32 touching = 0;
    for (const float distance : {0.5f * (kStripGap - kStripWidth), kStripGap - kStripWidth, 1.5f * kStripGap}) {
        for (uint32 vertex = 0; vertex < strips.PartOfVertex.size(); ++vertex) {
            const Vector3 point = PositionOf(strips.Geometry, vertex);
            const uint32 part = strips.PartOfVertex[vertex];
            const bool expected = TouchesAnyTriangleOfAnotherPart(strips, point, part, distance);
            ASSERT_EQ(triangles.TouchesAnotherPart(point, strips.PartOfVertex, part, distance), expected)
                << "vertex " << vertex << " at distance " << distance;
            touching += expected ? 1u : 0u;
        }
    }
    EXPECT_GT(touching, 0u);
    EXPECT_LT(touching, 3u * strips.PartOfVertex.size());
}

TEST(MeshTriangleTree, TheNearestDistanceHasTheBitsOfASearchOverAllTriangles) {
    const StripMesh strips = MakeStripsWithAFarTriangle(8);
    MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
    for (const Vector3& point : PointsAroundTheStrips())
        EXPECT_EQ(triangles.NearestDistanceSquared(point, 0.0f), NearestDistanceSquaredOfAll(strips.Geometry, point))
            << point.x << " " << point.y << " " << point.z;
}

// The broken triangle comes first or last, so it is the first guess of a search or the last triangle that it measures.
TEST(MeshTriangleTree, ATriangleWithACornerThatIsNoNumberIsNearToNothing) {
    constexpr float kNoNumber = std::numeric_limits<float>::quiet_NaN();
    const Vector3 point(0.0f, 0.0f, 1.0f);
    for (const uint32 broken : {0u, 1u}) {
        StripMesh strips;
        for (uint32 part = 0; part < 2; ++part) {
            AppendVertex(strips, {part == broken ? kNoNumber : 0.0f, 0.0f, 0.0f}, part);
            AppendVertex(strips, {1.0f, 0.0f, 0.0f}, part);
            AppendVertex(strips, {0.0f, 1.0f, 0.0f}, part);
        }
        strips.Geometry.Indices = {0, 1, 2, 3, 4, 5};
        MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
        EXPECT_EQ(triangles.NearestDistanceSquared(point, 0.0f), 1.0f) << "broken triangle " << broken;
        EXPECT_FALSE(triangles.TouchesAnotherPart(point, strips.PartOfVertex, 1u - broken, 10.0f));
        EXPECT_TRUE(triangles.TouchesAnotherPart(point, strips.PartOfVertex, broken, 10.0f));
    }
}

TEST(MeshTriangleTree, ATriangleWithoutAreaIsALine) {
    StripMesh strips = MakeStripsWithAFarTriangle(4);
    for (size_t first = 0; first < strips.Geometry.Indices.size(); first += 6)
        strips.Geometry.Indices[first + 2] = strips.Geometry.Indices[first + 1];
    MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
    for (const Vector3& point : PointsAroundTheStrips()) {
        EXPECT_EQ(triangles.NearestDistanceSquared(point, 0.0f), NearestDistanceSquaredOfAll(strips.Geometry, point));
        EXPECT_EQ(triangles.TouchesAnotherPart(point, strips.PartOfVertex, 1u, kStripGap),
                  TouchesAnyTriangleOfAnotherPart(strips, point, 1u, kStripGap));
    }
}

TEST(MeshTriangleTree, ASearchStopsAtTheFirstTriangleThatIsCloseEnough) {
    const StripMesh strips = MakeStripsWithAFarTriangle(8);
    MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
    constexpr float kCloseEnoughSquared = 0.05f * 0.05f;
    uint32 stoppedEarly = 0;
    for (const Vector3& point : PointsAroundTheStrips()) {
        const float nearest = NearestDistanceSquaredOfAll(strips.Geometry, point);
        const float found = triangles.NearestDistanceSquared(point, kCloseEnoughSquared);
        EXPECT_GE(found, nearest);
        stoppedEarly += found > nearest ? 1u : 0u;
        if (nearest > kCloseEnoughSquared) {
            EXPECT_EQ(found, nearest);
        } else {
            EXPECT_LE(found, kCloseEnoughSquared);
        }
    }
    EXPECT_GT(stoppedEarly, 0u);
}

// The hair of a character has thousands of loose strips near each other. A question looks at the few triangles near its
// point, whether it finds one or not, also where a far piece makes the box of the mesh large.
TEST(MeshTriangleTree, TheCostOfAQuestionDoesNotGrowWithTheCountOfLooseStrips) {
    constexpr uint64 kMostTrianglesPerQuestion = 256;
    for (const uint32 rows : {16u, 64u}) {
        const StripMesh strips = MakeStripsWithAFarTriangle(rows);
        for (const float distance : {0.5f * (kStripGap - kStripWidth), 1.5f * kStripGap}) {
            MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
            for (uint32 vertex = 0; vertex < strips.PartOfVertex.size(); ++vertex)
                triangles.TouchesAnotherPart(PositionOf(strips.Geometry, vertex), strips.PartOfVertex,
                                             strips.PartOfVertex[vertex], distance);
            EXPECT_LE(triangles.MeasuredTriangleCountForTest(), kMostTrianglesPerQuestion * strips.PartOfVertex.size())
                << strips.Geometry.Indices.size() / 3 << " triangles, distance " << distance;
        }
        MeshTriangleTree triangles(strips.Geometry.Vertices, strips.Geometry.Indices);
        const Vector<Vector3> points = PointsAroundTheStrips();
        for (const Vector3& point : points)
            triangles.NearestDistanceSquared(point, 0.0f);
        EXPECT_LE(triangles.MeasuredTriangleCountForTest(), kMostTrianglesPerQuestion * points.size())
            << strips.Geometry.Indices.size() / 3 << " triangles, nearest one";
    }
}
