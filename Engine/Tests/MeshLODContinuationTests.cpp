// The generated level chain continues below its configured levels (MeshLODGenerator.cpp, AppendContinuationLevels).
// The procedural fixtures stand in for seven kinds of content: a small dense plant of many separate parts, a tuft of
// thin blades and stems, a smooth lumpy rock, a wall kit piece with a window opening, a ring of flat leaves, a bare
// tree and a sheet of small cards.

#include "Assets/MeshLODGenerator.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "MeshLevelViews.h"
#include "MeshLevelZeroBox.h"
#include "Types/Color.h"
#include "Types/Fnv1a.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <numbers>

using namespace GameEngine;
using Mathematics::Vector2;
using Mathematics::Vector3;

namespace {

constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;

Vector3 PositionOf(const Vertex& vertex) {
    return {vertex.Position[0], vertex.Position[1], vertex.Position[2]};
}

uint32 AddVertex(Mesh& mesh, const Vector3& position, const Vector3& normal, float u, float v) {
    Vertex vertex{};
    for (size_t axis = 0; axis < 3; ++axis) {
        vertex.Position[axis] = position[axis];
        vertex.Normal[axis] = normal[axis];
    }
    vertex.TexCoords[0] = u;
    vertex.TexCoords[1] = v;
    mesh.Vertices.push_back(vertex);
    return static_cast<uint32>(mesh.Vertices.size() - 1u);
}

// A linear congruential sequence, the same on every platform.
class FixtureRandom {
public:
    explicit FixtureRandom(uint32 seed) : m_State(seed) {}
    float Uniform(float low, float high) {
        m_State = 1664525u * m_State + 1013904223u;
        return low + (high - low) * (static_cast<float>(m_State >> 8) / 16777216.0f);
    }

private:
    uint32 m_State;
};

// A part from a (rows + 1) x (columns + 1) grid of points, row-major, with UV (column, row) and normals from
// the grid's neighbors.
void AddGridPart(Mesh& mesh, uint32 rows, uint32 columns, const Vector<Vector3>& points) {
    const uint32 base = static_cast<uint32>(mesh.Vertices.size());
    const uint32 stride = columns + 1u;
    for (uint32 r = 0; r <= rows; ++r) {
        for (uint32 c = 0; c <= columns; ++c) {
            const Vector3 alongColumns = points[r * stride + std::min(c + 1u, columns)] -
                                         points[r * stride + (c > 0u ? c - 1u : 0u)];
            const Vector3 alongRows = points[std::min(r + 1u, rows) * stride + c] -
                                      points[(r > 0u ? r - 1u : 0u) * stride + c];
            AddVertex(mesh, points[r * stride + c], Vector3::Cross(alongColumns, alongRows).NormalizeOrZero(),
                      static_cast<float>(c) / static_cast<float>(columns),
                      static_cast<float>(r) / static_cast<float>(rows));
        }
    }
    for (uint32 r = 0; r < rows; ++r) {
        for (uint32 c = 0; c < columns; ++c) {
            const uint32 i0 = base + r * stride + c;
            mesh.Indices.insert(mesh.Indices.end(),
                                {i0, i0 + stride, i0 + 1u, i0 + 1u, i0 + stride, i0 + stride + 1u});
        }
    }
}

float Fraction(uint32 step, uint32 steps) {
    return static_cast<float>(step) / static_cast<float>(steps);
}

struct PlantShape {
    uint32 Seed;
    uint32 Blades;
    uint32 BladeRows;
    uint32 Cards;
    uint32 Flowers;
};

// A 0.35 m tall bush: curved blades, bent leaf cards, and flower heads on stems, each a separate part.
Mesh MakePlant(const PlantShape& shape) {
    Mesh mesh;
    FixtureRandom random(shape.Seed);
    for (uint32 blade = 0; blade < shape.Blades; ++blade) {
        const float yaw = random.Uniform(0.0f, kTwoPi);
        const float lean = random.Uniform(0.15f, 0.6f);
        const float height = random.Uniform(0.16f, 0.32f);
        const float width = random.Uniform(0.008f, 0.016f);
        const Vector3 root(random.Uniform(-0.03f, 0.03f), 0.0f, random.Uniform(-0.03f, 0.03f));
        const Vector3 direction(std::cos(yaw), 0.0f, std::sin(yaw));
        const Vector3 side(-direction.z, 0.0f, direction.x);
        Vector<Vector3> points;
        for (uint32 r = 0; r <= shape.BladeRows; ++r) {
            const float t = Fraction(r, shape.BladeRows);
            const Vector3 center = root + direction * (lean * t * t * height) + Vector3(0.0f, height * t, 0.0f);
            for (uint32 c = 0; c <= 3u; ++c)
                points.push_back(center + side * (width * (1.0f - 0.85f * t) * (2.0f * Fraction(c, 3u) - 1.0f)));
        }
        AddGridPart(mesh, shape.BladeRows, 3u, points);
    }
    for (uint32 card = 0; card < shape.Cards; ++card) {
        const float yaw = random.Uniform(0.0f, kTwoPi);
        const float tilt = random.Uniform(0.3f, 1.1f);
        const float size = random.Uniform(0.06f, 0.1f);
        const float height = random.Uniform(0.04f, 0.2f);
        const float reach = random.Uniform(0.02f, 0.12f);
        const Vector3 direction(std::cos(yaw), 0.0f, std::sin(yaw));
        const Vector3 side(-direction.z, 0.0f, direction.x);
        const Vector3 origin = direction * reach + Vector3(0.0f, height, 0.0f);
        Vector<Vector3> points;
        for (uint32 r = 0; r <= 4u; ++r) {
            const float out = size * Fraction(r, 4u);
            for (uint32 c = 0; c <= 4u; ++c) {
                const float across = Fraction(c, 4u) - 0.5f;
                const float curl = size * across * across;
                points.push_back(origin + direction * (out * std::cos(tilt)) + side * (size * across) +
                                 Vector3(0.0f, 0.5f * out * std::sin(tilt) + curl, 0.0f));
            }
        }
        AddGridPart(mesh, 4u, 4u, points);
    }
    for (uint32 flower = 0; flower < shape.Flowers; ++flower) {
        const float yaw = random.Uniform(0.0f, kTwoPi);
        const float reach = random.Uniform(0.04f, 0.15f);
        const Vector3 center(std::cos(yaw) * reach, random.Uniform(0.22f, 0.34f), std::sin(yaw) * reach);
        const float radius = random.Uniform(0.012f, 0.022f);
        Vector<Vector3> head;
        for (uint32 r = 0; r <= 6u; ++r) {
            const float theta = std::numbers::pi_v<float> * Fraction(r, 6u);
            for (uint32 c = 0; c <= 8u; ++c) {
                const float phi = kTwoPi * Fraction(c, 8u);
                head.push_back(center + Vector3(std::sin(theta) * std::cos(phi), std::cos(theta),
                                                std::sin(theta) * std::sin(phi)) * radius);
            }
        }
        AddGridPart(mesh, 6u, 8u, head);
        Vector<Vector3> stem;
        for (uint32 r = 0; r <= 6u; ++r) {
            for (uint32 c = 0; c <= 4u; ++c) {
                const float phi = kTwoPi * Fraction(c, 4u);
                stem.push_back(center * Fraction(r, 6u) + Vector3(std::cos(phi), 0.0f, std::sin(phi)) * 0.003f);
            }
        }
        AddGridPart(mesh, 6u, 4u, stem);
    }
    return mesh;
}

// About 3,800 triangles in 80 small parts.
Mesh MakeFinePlant() {
    return MakePlant({.Seed = 7u, .Blades = 40u, .BladeRows = 8u, .Cards = 24u, .Flowers = 8u});
}

// About 3,400 triangles in 48 larger parts. Its first added level can cover about twice what it must, so a rounding
// difference between compilers does not end the chain.
Mesh MakeBroadPlant() {
    return MakePlant({.Seed = 36u, .Blades = 24u, .BladeRows = 16u, .Cards = 16u, .Flowers = 4u});
}

// About 4,800 triangles of thin parts only: 40 curved blades of 3 x 16 quads, 1 to 2 cm wide at the root,
// and 8 stems of 3 mm radius, each a separate part of a 0.35 m tall tuft.
Mesh MakeTuft() {
    Mesh mesh;
    FixtureRandom random(5u);
    for (uint32 blade = 0; blade < 40u; ++blade) {
        const float yaw = random.Uniform(0.0f, kTwoPi);
        const float lean = random.Uniform(0.15f, 0.6f);
        const float height = random.Uniform(0.16f, 0.32f);
        const float width = random.Uniform(0.008f, 0.016f);
        const Vector3 root(random.Uniform(-0.03f, 0.03f), 0.0f, random.Uniform(-0.03f, 0.03f));
        const Vector3 direction(std::cos(yaw), 0.0f, std::sin(yaw));
        const Vector3 side(-direction.z, 0.0f, direction.x);
        Vector<Vector3> points;
        for (uint32 r = 0; r <= 16u; ++r) {
            const float t = Fraction(r, 16u);
            const Vector3 center = root + direction * (lean * t * t * height) + Vector3(0.0f, height * t, 0.0f);
            for (uint32 c = 0; c <= 3u; ++c)
                points.push_back(center + side * (width * (1.0f - 0.85f * t) * (2.0f * Fraction(c, 3u) - 1.0f)));
        }
        AddGridPart(mesh, 16u, 3u, points);
    }
    for (uint32 stem = 0; stem < 8u; ++stem) {
        const float yaw = random.Uniform(0.0f, kTwoPi);
        const float reach = random.Uniform(0.04f, 0.15f);
        const Vector3 top(std::cos(yaw) * reach, random.Uniform(0.22f, 0.34f), std::sin(yaw) * reach);
        Vector<Vector3> points;
        for (uint32 r = 0; r <= 10u; ++r) {
            for (uint32 c = 0; c <= 6u; ++c) {
                const float phi = kTwoPi * Fraction(c, 6u);
                points.push_back(top * Fraction(r, 10u) + Vector3(std::cos(phi), 0.0f, std::sin(phi)) * 0.003f);
            }
        }
        AddGridPart(mesh, 10u, 6u, points);
    }
    return mesh;
}

// A smooth lumpy rock of about 4,000 triangles: a latitude-longitude sphere with a UV seam, its radius
// moved by three crossed waves and flattened to 0.7 in Y.
Mesh MakeRock() {
    constexpr uint32 kRings = 32u;
    constexpr uint32 kSegments = 64u;
    Mesh mesh;
    for (uint32 ring = 0; ring <= kRings; ++ring) {
        const float theta = std::numbers::pi_v<float> * Fraction(ring, kRings);
        for (uint32 segment = 0; segment <= kSegments; ++segment) {
            const float phi = kTwoPi * Fraction(segment % kSegments, kSegments);
            const Vector3 unit(std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi));
            const float radius = 1.0f +
                                 0.14f * std::sin(3.1f * unit.x + 0.4f) * std::sin(2.7f * unit.y + 1.3f) +
                                 0.08f * std::sin(6.3f * unit.z + 2.1f) * std::sin(5.9f * unit.x + 0.7f) +
                                 0.04f * std::sin(11.7f * unit.y + 0.2f) * std::sin(12.9f * unit.z + 1.9f);
            AddVertex(mesh, Vector3(unit.x * radius, unit.y * radius * 0.7f, unit.z * radius), unit,
                      Fraction(segment, kSegments), Fraction(ring, kRings));
        }
    }
    const uint32 stride = kSegments + 1u;
    for (uint32 ring = 0; ring < kRings; ++ring) {
        for (uint32 segment = 0; segment < kSegments; ++segment) {
            const uint32 i0 = ring * stride + segment;
            if (ring > 0u)
                mesh.Indices.insert(mesh.Indices.end(), {i0, i0 + 1u, i0 + stride});
            if (ring + 1u < kRings)
                mesh.Indices.insert(mesh.Indices.end(), {i0 + 1u, i0 + stride + 1u, i0 + stride});
        }
    }
    return mesh;
}

// A flat-shaded box: six faces of four vertices each.
void AddBox(Mesh& mesh, const Vector3& low, const Vector3& high) {
    const Vector3 corners[8] = {
        {low.x, low.y, low.z},  {high.x, low.y, low.z},  {high.x, high.y, low.z},  {low.x, high.y, low.z},
        {low.x, low.y, high.z}, {high.x, low.y, high.z}, {high.x, high.y, high.z}, {low.x, high.y, high.z}};
    // Corners of each face counter-clockwise seen from outside, then the face's normal.
    const uint32 faces[6][4] = {{0, 3, 2, 1}, {5, 6, 7, 4}, {4, 7, 3, 0}, {1, 2, 6, 5}, {3, 7, 6, 2}, {4, 0, 1, 5}};
    const Vector3 normals[6] = {{0.0f, 0.0f, -1.0f}, {0.0f, 0.0f, 1.0f}, {-1.0f, 0.0f, 0.0f},
                                {1.0f, 0.0f, 0.0f},  {0.0f, 1.0f, 0.0f}, {0.0f, -1.0f, 0.0f}};
    for (uint32 face = 0; face < 6u; ++face) {
        uint32 ids[4];
        for (uint32 k = 0; k < 4u; ++k) {
            const Vector3& corner = corners[faces[face][k]];
            ids[k] = AddVertex(mesh, corner, normals[face], corner.x + corner.z, corner.y);
        }
        mesh.Indices.insert(mesh.Indices.end(), {ids[0], ids[1], ids[2], ids[0], ids[2], ids[3]});
    }
}

// A 4 x 3 x 0.3 m wall kit piece: two faces of 16 x 12 cells around a window opening, the opening's jambs, a
// frame, a sill and stepped brick blocks on the front face. Its side and top borders lie on its box planes.
Mesh MakeWall() {
    constexpr uint32 kColumns = 16u, kRows = 12u;
    constexpr float kWidth = 4.0f, kHeight = 3.0f, kDepth = 0.3f;
    constexpr uint32 kWindowColumn0 = 6u, kWindowColumn1 = 10u, kWindowRow0 = 4u, kWindowRow1 = 9u;
    Mesh mesh;
    for (const bool back : {false, true}) {
        const float z = back ? kDepth : 0.0f;
        const uint32 base = static_cast<uint32>(mesh.Vertices.size());
        for (uint32 r = 0; r <= kRows; ++r) {
            for (uint32 c = 0; c <= kColumns; ++c) {
                const Vector3 p(kWidth * Fraction(c, kColumns), kHeight * Fraction(r, kRows), z);
                AddVertex(mesh, p, Vector3(0.0f, 0.0f, back ? 1.0f : -1.0f), p.x * 0.5f, p.y * 0.5f);
            }
        }
        const uint32 stride = kColumns + 1u;
        for (uint32 r = 0; r < kRows; ++r) {
            for (uint32 c = 0; c < kColumns; ++c) {
                if (c >= kWindowColumn0 && c < kWindowColumn1 && r >= kWindowRow0 && r < kWindowRow1)
                    continue;
                const uint32 i0 = base + r * stride + c;
                if (back)
                    mesh.Indices.insert(mesh.Indices.end(),
                                        {i0, i0 + 1u, i0 + stride, i0 + 1u, i0 + stride + 1u, i0 + stride});
                else
                    mesh.Indices.insert(mesh.Indices.end(),
                                        {i0, i0 + stride, i0 + 1u, i0 + 1u, i0 + stride, i0 + stride + 1u});
            }
        }
    }
    const float wx0 = kWidth * Fraction(kWindowColumn0, kColumns), wx1 = kWidth * Fraction(kWindowColumn1, kColumns);
    const float wy0 = kHeight * Fraction(kWindowRow0, kRows), wy1 = kHeight * Fraction(kWindowRow1, kRows);
    // Each jamb runs from its first corner to its second through the wall's depth.
    const Vector3 jambs[4][3] = {{{wx0, wy0, 0.0f}, {wx0, wy1, 0.0f}, {1.0f, 0.0f, 0.0f}},
                                 {{wx1, wy1, 0.0f}, {wx1, wy0, 0.0f}, {-1.0f, 0.0f, 0.0f}},
                                 {{wx1, wy0, 0.0f}, {wx0, wy0, 0.0f}, {0.0f, 1.0f, 0.0f}},
                                 {{wx0, wy1, 0.0f}, {wx1, wy1, 0.0f}, {0.0f, -1.0f, 0.0f}}};
    const Vector3 depth(0.0f, 0.0f, kDepth);
    for (const auto& jamb : jambs) {
        const uint32 i0 = AddVertex(mesh, jamb[0], jamb[2], jamb[0].x, jamb[0].y);
        const uint32 i1 = AddVertex(mesh, jamb[0] + depth, jamb[2], jamb[0].x + kDepth, jamb[0].y);
        const uint32 i2 = AddVertex(mesh, jamb[1], jamb[2], jamb[1].x, jamb[1].y);
        const uint32 i3 = AddVertex(mesh, jamb[1] + depth, jamb[2], jamb[1].x + kDepth, jamb[1].y);
        mesh.Indices.insert(mesh.Indices.end(), {i0, i1, i2, i1, i3, i2});
    }
    constexpr float kFrame = 0.1f;
    AddBox(mesh, {wx0 - kFrame, wy0 - kFrame, -0.06f}, {wx1 + kFrame, wy0, 0.0f});
    AddBox(mesh, {wx0 - kFrame, wy1, -0.06f}, {wx1 + kFrame, wy1 + kFrame, 0.0f});
    AddBox(mesh, {wx0 - kFrame, wy0, -0.06f}, {wx0, wy1, 0.0f});
    AddBox(mesh, {wx1, wy0, -0.06f}, {wx1 + kFrame, wy1, 0.0f});
    AddBox(mesh, {wx0 - 0.15f, wy0 - 0.16f, -0.14f}, {wx1 + 0.15f, wy0 - kFrame, 0.0f});
    FixtureRandom random(11u);
    for (uint32 r = 0; r < 10u; ++r) {
        for (uint32 c = 0; c < 8u; ++c) {
            const float x = 0.05f + static_cast<float>(c) * 0.49f + (r % 2u != 0u ? 0.24f : 0.0f);
            const float y = 0.05f + static_cast<float>(r) * 0.29f;
            const bool nearWindow =
                wx0 - 0.3f < x + 0.44f && x < wx1 + 0.3f && wy0 - 0.3f < y + 0.24f && y < wy1 + 0.3f;
            if (x + 0.44f > kWidth - 0.02f || nearWindow)
                continue;
            const float proud = random.Uniform(0.01f, 0.03f);
            AddBox(mesh, {x, y, -proud}, {x + 0.44f, y + 0.24f, 0.0f});
            AddBox(mesh, {x + 0.03f, y + 0.03f, -proud - 0.01f}, {x + 0.41f, y + 0.21f, -proud});
        }
    }
    return mesh;
}

// sin(k * pi / 6) for k = 0 to 11 and sin(k * pi / 16) for k = 0 to 8, as literals: std::sin and std::cos can
// differ by an ulp between C runtimes, and such a difference can change the order of the collapses.
constexpr float kSinSixths[12] = {0.0f, 0.5f, 0.86602540378443865f, 1.0f, 0.86602540378443865f, 0.5f,
                                  0.0f, -0.5f, -0.86602540378443865f, -1.0f, -0.86602540378443865f, -0.5f};
constexpr float kSinSixteenths[9] = {0.0f, 0.19509032201612826f, 0.38268343236508977f, 0.55557023301960222f,
                                     0.70710678118654752f, 0.83146961230254524f, 0.92387953251128676f,
                                     0.98078528040323044f, 1.0f};

// 768 triangles: 12 flat upright leaves of 16 x 2 quads on a ring of 0.12 m radius, 0.24 to 0.32 m tall, roots 0 to
// 5 cm above the ground. A leaf is widest at half its height, so simplification cuts its sides off and a
// continuation level grows the leaf past its LOD0 outline to keep its coverage. The seed sets the sizes.
Mesh MakeLeaves(uint32 seed) {
    constexpr uint32 kLeaves = 12u, kRows = 16u, kColumns = 2u;
    Mesh mesh;
    FixtureRandom random(seed);
    for (uint32 leaf = 0; leaf < kLeaves; ++leaf) {
        const float sinYaw = kSinSixths[leaf];
        const float cosYaw = kSinSixths[(leaf + 3u) % kLeaves];
        const float height = random.Uniform(0.24f, 0.32f);
        const float width = random.Uniform(0.02f, 0.03f);
        const Vector3 root(cosYaw * 0.12f, random.Uniform(0.0f, 0.05f), sinYaw * 0.12f);
        const Vector3 side(-sinYaw, 0.0f, cosYaw);
        Vector<Vector3> points;
        for (uint32 r = 0; r <= kRows; ++r) {
            const float t = Fraction(r, kRows);
            const float halfWidth = width * (0.15f + 2.0f * kSinSixteenths[std::min(r, kRows - r)]);
            for (uint32 c = 0; c <= kColumns; ++c)
                points.push_back(root + Vector3(0.0f, height * t, 0.0f) +
                                 side * (halfWidth * (2.0f * Fraction(c, kColumns) - 1.0f)));
        }
        AddGridPart(mesh, kRows, kColumns, points);
    }
    return mesh;
}

// A closed ring of 12 / `sideStep` sides around the line from `low` to `high`, in `rows` rows, that narrows to 0.3 of
// its radius at `high`.
void AddTaperedTube(Mesh& mesh, const Vector3& low, const Vector3& high, float radius, uint32 rows, uint32 sideStep) {
    const Vector3 axis = (high - low).NormalizeOrZero();
    const Vector3 up = std::abs(axis.y) < 0.9f ? Vector3(0.0f, 1.0f, 0.0f) : Vector3(1.0f, 0.0f, 0.0f);
    const Vector3 across = Vector3::Cross(up, axis).NormalizeOrZero();
    const Vector3 around = Vector3::Cross(axis, across);
    const uint32 sides = 12u / sideStep;
    Vector<Vector3> points;
    for (uint32 r = 0; r <= rows; ++r) {
        const float t = Fraction(r, rows);
        for (uint32 c = 0; c <= sides; ++c) {
            const uint32 angle = (c % sides) * sideStep;
            points.push_back(low + (high - low) * t +
                             (across * kSinSixths[(angle + 3u) % 12u] + around * kSinSixths[angle]) *
                                 (radius * (1.0f - 0.7f * t)));
        }
    }
    AddGridPart(mesh, rows, sides, points);
}

// 3,456 triangles: a 4 m trunk and 32 branches that start on its axis, each a separate part. The branches cross each
// other and the trunk, so the coverage grows more slowly than the square of the widening of the parts.
Mesh MakeBareTree() {
    Mesh mesh;
    FixtureRandom random(1u);
    AddTaperedTube(mesh, {0.0f, 0.0f, 0.0f}, {0.0f, 4.0f, 0.0f}, 0.12f, 16u, 1u);
    for (uint32 branch = 0; branch < 32u; ++branch) {
        const float x = random.Uniform(-1.0f, 1.0f);
        const float z = random.Uniform(-1.0f, 1.0f);
        const Vector3 outward = Vector3(x, 0.0f, z).NormalizeOrZero();
        const Vector3 root(0.0f, random.Uniform(1.2f, 3.8f), 0.0f);
        const float rise = random.Uniform(0.2f, 0.9f);
        const float length = random.Uniform(0.6f, 1.6f);
        AddTaperedTube(mesh, root, root + (outward + Vector3(0.0f, rise, 0.0f)) * length, random.Uniform(0.02f, 0.06f),
                       8u, 2u);
    }
    return mesh;
}

// 800 triangles: 400 separate square cards of 0.1 m on a 2 m sheet. Simplification takes whole cards away, so the
// cards that a far level keeps cannot cover for the others at any scale the generator allows.
Mesh MakeCardSheet() {
    Mesh mesh;
    FixtureRandom random(1u);
    for (uint32 card = 0; card < 400u; ++card) {
        const float x = random.Uniform(-1.0f, 1.0f);
        const float y = random.Uniform(-1.0f, 1.0f);
        const Vector3 low(x, y, random.Uniform(-0.02f, 0.02f));
        AddGridPart(mesh, 1u, 1u,
                    {low, low + Vector3(0.1f, 0.0f, 0.0f), low + Vector3(0.0f, 0.1f, 0.0f),
                     low + Vector3(0.1f, 0.1f, 0.0f)});
    }
    return mesh;
}

float MaxExtent(const Mesh& mesh) {
    Vector3 low = PositionOf(mesh.Vertices[0]);
    Vector3 high = low;
    for (const Vertex& vertex : mesh.Vertices) {
        for (size_t axis = 0; axis < 3; ++axis) {
            low[axis] = std::min(low[axis], vertex.Position[axis]);
            high[axis] = std::max(high[axis], vertex.Position[axis]);
        }
    }
    return std::max({high.x - low.x, high.y - low.y, high.z - low.z});
}

// The squared distance from `point` to the nearest triangle of `indices` over `vertices`, by testing every
// triangle.
float NearestSquared(const Vector<Vertex>& vertices, const Vector<uint32>& indices, const Vector3& point) {
    float best = std::numeric_limits<float>::max();
    for (size_t first = 0; first + 2 < indices.size(); first += 3) {
        const Vector3 nearest = Mathematics::ClosestPointOnTriangle(
            point, PositionOf(vertices[indices[first]]), PositionOf(vertices[indices[first + 1]]),
            PositionOf(vertices[indices[first + 2]]));
        best = std::min(best, (nearest - point).LengthSquared());
    }
    return best;
}

// The vertices that a level's indices address: its own block, or LOD0's vertices.
const Vector<Vertex>& LevelVertices(const Mesh& mesh, const MeshLODs& lods, uint32 level) {
    return lods.LodVertices[level].empty() ? mesh.Vertices : lods.LodVertices[level];
}

// The distance between a level and LOD0 at the samples the generator measures, as a fraction of the mesh
// extent: LOD0's vertices and triangle centers against the level, and the level's corners, edge midpoints and
// triangle centers against LOD0.
float MeasuredDistanceToLevelZero(const Mesh& mesh, const Vector<Vertex>& levelVertices,
                                  const Vector<uint32>& level) {
    float farthestSq = 0.0f;
    for (size_t first = 0; first + 2 < mesh.Indices.size(); first += 3) {
        Vector3 center;
        for (size_t corner = 0; corner < 3; ++corner) {
            const Vector3 position = PositionOf(mesh.Vertices[mesh.Indices[first + corner]]);
            center = center + position;
            farthestSq = std::max(farthestSq, NearestSquared(levelVertices, level, position));
        }
        farthestSq = std::max(farthestSq, NearestSquared(levelVertices, level, center / 3.0f));
    }
    for (size_t first = 0; first + 2 < level.size(); first += 3) {
        const Vector3 a = PositionOf(levelVertices[level[first]]);
        const Vector3 b = PositionOf(levelVertices[level[first + 1]]);
        const Vector3 c = PositionOf(levelVertices[level[first + 2]]);
        for (const Vector3& sample : {a, b, c, (a + b) * 0.5f, (b + c) * 0.5f, (c + a) * 0.5f, (a + b + c) / 3.0f})
            farthestSq = std::max(farthestSq, NearestSquared(mesh.Vertices, mesh.Indices, sample));
    }
    return std::sqrt(farthestSq) / MaxExtent(mesh);
}

// Every byte of the configured levels (0 to 3): indices, achieved error, sloppy flag and own vertices.
uint64 ConfiguredLevelsDigest(const MeshLODs& lods) {
    uint64 digest = Hashing::kFnv1a64OffsetBasis;
    const uint32 levels = std::min(lods.LodCount(), MeshLODConfig::kMaxLODs);
    digest = Hashing::Fnv1a64Value(digest, levels);
    for (uint32 level = 0; level < levels; ++level) {
        digest = Hashing::Fnv1a64Values(digest, lods.LodIndices[level]);
        digest = Hashing::Fnv1a64Value(digest, lods.LodErrors[level]);
        digest = Hashing::Fnv1a64Value(digest, lods.LodSloppy[level]);
        digest = Hashing::Fnv1a64Value(digest, static_cast<uint64>(lods.LodVertices[level].size()));
        if (!lods.LodVertices[level].empty())
            digest = Hashing::Fnv1a64(lods.LodVertices[level].data(), lods.LodVertices[level].size() * sizeof(Vertex),
                                      digest);
    }
    return digest;
}

struct Fixture {
    const char* Name;
    Mesh (*Make)();
    // ConfiguredLevelsDigest of the generator's output with no continuation, recorded with meshoptimizer 1.3.
    uint64 ConfiguredDigest;
};

// The levels of a mesh differ between macOS arm64 and Windows x64, so each has its own digests.
#if defined(__APPLE__)
constexpr Fixture kFixtures[] = {
    {"plant", MakeFinePlant, 0x83647dcc327cb88cull},
    {"rock", MakeRock, 0xa859c26be551cc58ull},
    {"wall", MakeWall, 0xb99f9f5cd6cc870eull},
};
#else
constexpr Fixture kFixtures[] = {
    {"plant", MakeFinePlant, 0x94de7e0a6fad863eull},
    {"rock", MakeRock, 0xb451cef1000e13ebull},
    {"wall", MakeWall, 0xabe5e313751626d3ull},
};
#endif

// Fixtures whose chain continues below the configured levels.
struct ContinuationCase {
    const char* Name;
    Mesh (*Make)();
    // Whether the first added level keeps its coverage with every part inside LOD0's box. The wall fills its
    // box and needs more.
    bool FitsLevelZeroBox;
};

constexpr ContinuationCase kContinuationCases[] = {
    {"tuft", MakeTuft, true},
    {"plant", MakeBroadPlant, true},
    {"rock", MakeRock, true},
    {"wall", MakeWall, false},
    {"bare tree", MakeBareTree, true},
};

// Vertex colors that look alike and name their vertex: red is 0.5 plus the vertex index in steps of 2^-20, which float
// holds exactly.
constexpr float kColorIndexScale = 1048576.0f;

void AddIndexColors(Mesh& mesh) {
    for (size_t vertex = 0; vertex < mesh.Vertices.size(); ++vertex) {
        const float offset = static_cast<float>(vertex) / kColorIndexScale;
        mesh.Color0.insert(mesh.Color0.end(), {0.5f + offset, 0.75f + offset, 0.25f + offset, 1.0f - offset});
    }
}

// The LOD0 vertex that gave `vertex` of a level its color.
size_t SourceVertex(const Vector<float>& levelColors, size_t vertex) {
    return static_cast<size_t>((levelColors[vertex * 4u] - 0.5f) * kColorIndexScale);
}

} // namespace

// The continuation leaves the configured levels of a chain byte for byte as the generator gave them
// without continuation levels. A generator change that moves them must bump kLodGeneratorVersion and
// record the new digests here, on each platform.
TEST(MeshLODContinuation, TheConfiguredLevelsKeepEveryByte) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    for (const Fixture& fixture : kFixtures) {
        const MeshLODs lods = GenerateMeshLODs(fixture.Make(), {});
        EXPECT_EQ(ConfiguredLevelsDigest(lods), fixture.ConfiguredDigest)
            << fixture.Name << ": 0x" << std::hex << ConfiguredLevelsDigest(lods);
    }
}

// A fixture chain that continues does so, and each continuation level records an
// error at least its measured distance to LOD0, so it engages only where that distance projects under the
// pixel budget.
TEST(MeshLODContinuation, EachContinuationLevelRecordsAtLeastItsMeasuredDistance) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    for (const ContinuationCase& fixture : kContinuationCases) {
        const Mesh mesh = fixture.Make();
        const MeshLODs lods = GenerateMeshLODs(mesh, {});
        EXPECT_GT(lods.ContinuationLevelCount, 0u) << fixture.Name << " must continue";
        if (lods.ContinuationLevelCount == 0u)
            continue;
        ASSERT_EQ(lods.LodCount(), MeshLODConfig::kMaxLODs + lods.ContinuationLevelCount) << fixture.Name;
        for (uint32 level = MeshLODConfig::kMaxLODs; level < lods.LodCount(); ++level) {
            EXPECT_EQ(lods.LodSloppy[level], 0u) << fixture.Name << " level " << level;
            const float measured =
                MeasuredDistanceToLevelZero(mesh, LevelVertices(mesh, lods, level), lods.LodIndices[level]);
            EXPECT_GE(lods.LodErrors[level], measured * (1.0f - 1e-5f))
                << fixture.Name << " level " << level << " (" << lods.TriangleCount(level) << " triangles)";
        }
    }
}

// A continuation level can keep its surface near LOD0's and still cut a piece off. The error that it records is at
// least twice the width of its widest missing patch, so it starts where that patch spans half of the pixel budget.
TEST(MeshLODContinuation, EachContinuationLevelRecordsTwiceItsWidestMissingPatch) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    for (const ContinuationCase& fixture : kContinuationCases) {
        const Mesh mesh = fixture.Make();
        const MeshLODs lods = GenerateMeshLODs(mesh, {});
        ASSERT_GT(lods.ContinuationLevelCount, 0u) << fixture.Name << " must continue";
        Vector<LevelSurface> surfaces;
        for (uint32 level = MeshLODConfig::kMaxLODs; level < lods.LodCount(); ++level)
            surfaces.push_back({LevelVertices(mesh, lods, level), lods.LodIndices[level], {}});
        const Mathematics::AABB box = TestUtils::LevelZeroBox(mesh);
        const Vector<float> patches = MeasureMissingPatches({mesh.Vertices, mesh.Indices, {}}, surfaces,
                                                            MakeLevelViewFrame(box.min, box.max));
        for (uint32 level = MeshLODConfig::kMaxLODs; level < lods.LodCount(); ++level)
            EXPECT_GE(lods.LodErrors[level] * MaxExtent(mesh), 2.0f * patches[level - MeshLODConfig::kMaxLODs])
                << fixture.Name << " level " << level << " (" << lods.TriangleCount(level) << " triangles)";
    }
}

// A mesh with too few triangles, a chain shorter than the configured levels, and an authored chain get no
// continuation level; the authored chain keeps its levels.
TEST(MeshLODContinuation, AChainThatCannotContinueGetsNoContinuationLevel) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    Mesh box;
    AddBox(box, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f});
    EXPECT_LT(GenerateMeshLODsInto(box), MeshLODConfig::kMaxLODs);
    EXPECT_EQ(box.ContinuationLODCount, 0u);

    MeshLODConfig twoLevels;
    twoLevels.LodCount = 2;
    Mesh rock = MakeRock();
    EXPECT_EQ(GenerateMeshLODsInto(rock, twoLevels), 2u);
    EXPECT_EQ(rock.ContinuationLODCount, 0u);

    Mesh authored = MakeRock();
    const Vector<uint32> firstTriangles(authored.Indices.begin(), authored.Indices.begin() + 300);
    authored.ExtraLODs.assign(MeshLODConfig::kMaxLODs - 1u, firstTriangles);
    authored.ExtraLODErrors.assign(MeshLODConfig::kMaxLODs - 1u, 0.0f);
    authored.ExtraLODSloppy.assign(MeshLODConfig::kMaxLODs - 1u, uint8{1});
    authored.AuthoredLODs = true;
    ModelAsset model(GUID{}, "authored-fixture.glb");
    model.SetMeshesForTest({authored});
    model.GenerateLODs({});
    EXPECT_EQ(model.GetMeshes()[0].LODCount(), MeshLODConfig::kMaxLODs);
    EXPECT_EQ(model.GetMeshes()[0].ContinuationLODCount, 0u);
}

namespace {

// Cells of one orthographic view in the coverage test: about 0.7 mm on the 0.35 m plant fixtures, well under
// the 6 mm of their thinnest part.
constexpr int32 kCoverageCells = 512;

// Twice the signed area of the triangle (a, b, p): which side of the line ab the point p is on.
float EdgeSide(const Vector2& a, const Vector2& b, const Vector2& p) {
    return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

// The cells that the triangles cover in an orthographic view along `direction`, over a square of
// `frameSize` meters centered on `center`, sampled at cell centers.
uint32 CoveredCells(const Vector<Vertex>& vertices, const Vector<uint32>& indices, const Vector3& direction,
                    const Vector3& center, float frameSize) {
    const Vector3 up = std::abs(direction.y) < 0.9f ? Vector3(0.0f, 1.0f, 0.0f) : Vector3(1.0f, 0.0f, 0.0f);
    const Vector3 across = Vector3::Cross(up, direction).NormalizeOrZero();
    const Vector3 down = Vector3::Cross(direction, across);
    const float cellsPerMeter = static_cast<float>(kCoverageCells) / frameSize;
    Vector<uint8> covered(static_cast<size_t>(kCoverageCells) * kCoverageCells, 0u);
    for (size_t first = 0; first + 2 < indices.size(); first += 3) {
        std::array<Vector2, 3> corners;
        for (size_t corner = 0; corner < 3; ++corner) {
            const Vector3 offset = PositionOf(vertices[indices[first + corner]]) - center;
            corners[corner] = Vector2(Vector3::Dot(offset, across) * cellsPerMeter + 0.5f * kCoverageCells,
                                      Vector3::Dot(offset, down) * cellsPerMeter + 0.5f * kCoverageCells);
        }
        const auto [lowX, highX] = std::minmax({corners[0].x, corners[1].x, corners[2].x});
        const auto [lowY, highY] = std::minmax({corners[0].y, corners[1].y, corners[2].y});
        const int32 firstColumn = std::max(0, static_cast<int32>(std::floor(lowX)));
        const int32 lastColumn = std::min(kCoverageCells - 1, static_cast<int32>(std::ceil(highX)));
        const int32 firstRow = std::max(0, static_cast<int32>(std::floor(lowY)));
        const int32 lastRow = std::min(kCoverageCells - 1, static_cast<int32>(std::ceil(highY)));
        for (int32 row = firstRow; row <= lastRow; ++row) {
            for (int32 column = firstColumn; column <= lastColumn; ++column) {
                const Vector2 cell(static_cast<float>(column) + 0.5f, static_cast<float>(row) + 0.5f);
                const float side0 = EdgeSide(corners[0], corners[1], cell);
                const float side1 = EdgeSide(corners[1], corners[2], cell);
                const float side2 = EdgeSide(corners[2], corners[0], cell);
                if ((side0 >= 0.0f && side1 >= 0.0f && side2 >= 0.0f) ||
                    (side0 <= 0.0f && side1 <= 0.0f && side2 <= 0.0f))
                    covered[static_cast<size_t>(row) * kCoverageCells + static_cast<size_t>(column)] = 1u;
            }
        }
    }
    uint32 count = 0;
    for (const uint8 cell : covered)
        count += cell;
    return count;
}

// The cells that a level covers per cell that LOD0 covers, summed over 13 views: the three axes, the six
// face diagonals and the four upper cube diagonals.
float CoverageOfLevel(const Mesh& mesh, const MeshLODs& lods, uint32 level) {
    Vector3 low = PositionOf(mesh.Vertices[0]);
    Vector3 high = low;
    for (const Vertex& vertex : mesh.Vertices) {
        for (size_t axis = 0; axis < 3; ++axis) {
            low[axis] = std::min(low[axis], vertex.Position[axis]);
            high[axis] = std::max(high[axis], vertex.Position[axis]);
        }
    }
    const Vector3 center = (low + high) * 0.5f;
    // Twice the diagonal, so a part that a level scales stays inside the view.
    const float frameSize = 2.0f * (high - low).Length();
    const std::array<Vector3, 13> directions = {{{1.0f, 0.0f, 0.0f},  {0.0f, 1.0f, 0.0f},  {0.0f, 0.0f, 1.0f},
                                                 {1.0f, 1.0f, 0.0f},  {1.0f, -1.0f, 0.0f}, {0.0f, 1.0f, 1.0f},
                                                 {0.0f, 1.0f, -1.0f}, {1.0f, 0.0f, 1.0f},  {1.0f, 0.0f, -1.0f},
                                                 {1.0f, 1.0f, 1.0f},  {-1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, -1.0f},
                                                 {-1.0f, 1.0f, -1.0f}}};
    uint64 levelCells = 0;
    uint64 lod0Cells = 0;
    for (const Vector3& direction : directions) {
        const Vector3 unit = direction.NormalizeOrZero();
        lod0Cells += CoveredCells(mesh.Vertices, mesh.Indices, unit, center, frameSize);
        levelCells +=
            CoveredCells(LevelVertices(mesh, lods, level), lods.LodIndices[level], unit, center, frameSize);
    }
    return static_cast<float>(static_cast<double>(levelCells) / static_cast<double>(std::max<uint64>(lod0Cells, 1u)));
}

} // namespace

// Simplification can shrink a thin part (a blade, a stem) to a sliver near LOD0's surface that covers almost nothing,
// so a far plant loses its density. Each continuation level covers as much as the last configured level: not less, and
// not more than the search for the least widening leaves over, because a wider level looks bloated.
TEST(MeshLODContinuation, EachContinuationLevelCoversAtLeastTheLastConfiguredLevel) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    // The difference between this test's raster and the generator's.
    constexpr float kRasterTolerance = 0.02f;
    // Coverage grows at most as the square of the widening, which the search leaves within 1/128 of the least one.
    constexpr float kSearchTolerance = 0.02f;
    for (const ContinuationCase& meshCase : kContinuationCases) {
        const Mesh mesh = meshCase.Make();
        const MeshLODs lods = GenerateMeshLODs(mesh, {});
        EXPECT_GT(lods.ContinuationLevelCount, 0u) << meshCase.Name << " must continue";
        const float lastConfigured = CoverageOfLevel(mesh, lods, MeshLODConfig::kMaxLODs - 1u);
        const float required = std::min(lastConfigured, 1.0f);
        for (uint32 level = MeshLODConfig::kMaxLODs; level < lods.LodCount(); ++level) {
            const float coverage = CoverageOfLevel(mesh, lods, level);
            EXPECT_GE(coverage, required - kRasterTolerance)
                << meshCase.Name << " level " << level << " (" << lods.TriangleCount(level) << " triangles)";
            EXPECT_LE(coverage, required + kRasterTolerance + kSearchTolerance)
                << meshCase.Name << " level " << level << " (" << lods.TriangleCount(level) << " triangles)";
        }
    }
}

// Vertex color does not shorten a chain or change its shape: a level that moves its vertices carries the color of each
// vertex's own source vertex, and the upload draws every level.
TEST(MeshLODContinuation, AMeshWithVertexColorContinuesLikeTheSameMeshWithoutAndKeepsTheColorOfEachVertex) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    uint32 ownVertexLevels = 0;
    for (const ContinuationCase& meshCase : kContinuationCases) {
        SCOPED_TRACE(meshCase.Name);
        Mesh plain = meshCase.Make();
        TestUtils::SetLevelZeroBox(plain);
        Mesh colored = plain;
        AddIndexColors(colored);
        GenerateMeshLODsInto(plain);
        GenerateMeshLODsInto(colored);
        EXPECT_GT(colored.ContinuationLODCount, 0u);
        ASSERT_EQ(colored.ContinuationLODCount, plain.ContinuationLODCount);
        ASSERT_TRUE(colored.ExtraLODs == plain.ExtraLODs) << "the color changed the triangles";
        ASSERT_EQ(colored.ExtraLODVertices.size(), plain.ExtraLODVertices.size());
        EXPECT_EQ(ResolveMeshLODGeometry(colored).LevelCount, colored.LODCount()) << "the upload drops levels";
        ASSERT_TRUE(colored.HasValidLODColor0());
        for (size_t level = 0; level < colored.ExtraLODVertices.size(); ++level) {
            const Vector<Vertex>& block = colored.ExtraLODVertices[level];
            if (block.empty())
                continue;
            ++ownVertexLevels;
            const Vector<float>& colors = colored.ExtraLODColor0[level];
            ASSERT_EQ(block.size(), plain.ExtraLODVertices[level].size());
            uint32 wrongVertices = 0;
            for (size_t vertex = 0; vertex < block.size(); ++vertex) {
                const size_t source = SourceVertex(colors, vertex);
                ASSERT_LT(source, colored.Vertices.size());
                // Normal and UV stay as the source vertex has them; only the position moves.
                const Vertex& from = colored.Vertices[source];
                const bool sameVertex = std::ranges::equal(block[vertex].Normal, from.Normal) &&
                                        std::ranges::equal(block[vertex].TexCoords, from.TexCoords);
                const bool sameColor = std::equal(colors.begin() + vertex * 4u, colors.begin() + vertex * 4u + 4u,
                                                  colored.Color0.begin() + source * 4u);
                const bool samePosition = std::ranges::equal(block[vertex].Position,
                                                             plain.ExtraLODVertices[level][vertex].Position);
                if (!sameVertex || !sameColor || !samePosition)
                    ++wrongVertices;
            }
            EXPECT_EQ(wrongVertices, 0u) << "level " << level + 1u << ", of " << block.size() << " vertices";
        }
    }
    EXPECT_GT(ownVertexLevels, 0u) << "no fixture has a level with its own vertices";
}

namespace {

// The mean vertex color (RGB) of a triangle list, by area.
ColorLinear MeanColor(const Vector<Vertex>& vertices, const Vector<uint32>& indices, const Vector<float>& colors) {
    ColorLinear sum;
    float areaSum = 0.0f;
    for (size_t first = 0; first + 2 < indices.size(); first += 3) {
        const Vector3 a = PositionOf(vertices[indices[first]]);
        const float area = 0.5f * Vector3::Cross(PositionOf(vertices[indices[first + 1]]) - a,
                                                 PositionOf(vertices[indices[first + 2]]) - a).Length();
        areaSum += area;
        for (size_t corner = 0; corner < 3; ++corner) {
            const size_t color = static_cast<size_t>(indices[first + corner]) * 4u;
            sum.r += colors[color] * area / 3.0f;
            sum.g += colors[color + 1u] * area / 3.0f;
            sum.b += colors[color + 2u] * area / 3.0f;
        }
    }
    return {sum.r / areaSum, sum.g / areaSum, sum.b / areaSum};
}

// The largest channel difference of two mean colors, as a fraction of the largest channel of LOD0's.
float ColorDistance(const ColorLinear& a, const ColorLinear& b, const ColorLinear& lod0) {
    return std::max({std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b)}) /
           std::max({lod0.r, lod0.g, lod0.b});
}

// Leaves of a seed whose first added level fits LOD0's box and whose next level would need more room.
Mesh MakeLeavesThatFitTheBoxOnce() {
    return MakeLeaves(9u);
}

// Leaves of a seed whose LOD3 loses bright tips and whose next level would gain them.
Mesh MakeLeavesThatRegainTheirTips() {
    return MakeLeaves(19u);
}

} // namespace

// A far mesh shows the mean of its colors, and simplification can drop the vertices that hold a glow or a tint. A chain
// ends at a level whose mean color is farther from LOD0's, or from the last configured level's, than those two are from
// each other by more than the tolerance. The fixtures have bright tips on dark stalks.
TEST(MeshLODContinuation, AChainEndsWhereALevelDoesNotKeepTheMeanColor) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    constexpr float kTolerance = 0.1f; // MeshLODGenerator.cpp, kMeanColorTolerance
    constexpr float kRoundingTolerance = 1e-3f;
    uint32 shorterChains = 0;
    Vector<ContinuationCase> cases(std::begin(kContinuationCases), std::end(kContinuationCases));
    cases.push_back({"leaves", MakeLeavesThatRegainTheirTips, true});
    for (const ContinuationCase& meshCase : cases) {
        SCOPED_TRACE(meshCase.Name);
        Mesh mesh = meshCase.Make();
        const uint32 plainLevels = GenerateMeshLODs(mesh, {}).ContinuationLevelCount;
        TestUtils::SetLevelZeroBox(mesh);
        const float tipHeight = mesh.MinBounds[1] + 0.65f * (mesh.MaxBounds[1] - mesh.MinBounds[1]);
        for (const Vertex& vertex : mesh.Vertices) {
            const bool tip = vertex.Position[1] > tipHeight;
            mesh.Color0.insert(mesh.Color0.end(), {tip ? 0.1f : 0.02f, tip ? 0.9f : 0.05f, tip ? 0.8f : 0.02f, 1.0f});
        }
        GenerateMeshLODsInto(mesh);
        const ColorLinear lod0Color = MeanColor(mesh.Vertices, mesh.Indices, mesh.Color0);
        const uint32 lastConfigured = mesh.ConfiguredLODCount() - 1u;
        const ColorLinear lastColor = MeanColor(mesh.Vertices, mesh.LODIndices(lastConfigured), mesh.Color0);
        const float allowed = ColorDistance(lastColor, lod0Color, lod0Color) + kTolerance + kRoundingTolerance;
        for (uint32 level = lastConfigured + 1u; level < mesh.LODCount(); ++level) {
            const bool own = !mesh.ExtraLODVertices[level - 1u].empty();
            const ColorLinear color =
                MeanColor(own ? mesh.ExtraLODVertices[level - 1u] : mesh.Vertices, mesh.LODIndices(level),
                          own ? mesh.ExtraLODColor0[level - 1u] : mesh.Color0);
            EXPECT_LE(ColorDistance(color, lod0Color, lod0Color), allowed) << "level " << level << " to LOD0";
            EXPECT_LE(ColorDistance(color, lastColor, lod0Color), allowed)
                << "level " << level << " to the last configured level";
        }
        shorterChains += mesh.ContinuationLODCount < plainLevels ? 1u : 0u;
    }
    EXPECT_GT(shorterChains, 0u) << "no fixture loses its color: the test misses the case";
}

// The levels of a chain share one culling sphere, and a larger one passes more instances in every view. A level that
// keeps its coverage inside LOD0's box keeps LOD0's sphere. Only a first added level that needs more room makes it
// larger, by a bounded factor. A chain ends at a later level that needs more room.
TEST(MeshLODContinuation, AChainKeepsTheCullingSphereOfLevelZeroWhereItsPartsFitTheBox) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    // The box center rounds, so a vertex on a face can lie an ulp outside the half extent.
    constexpr float kRoundingTolerance = 1e-6f;
    constexpr float kMaxSphereGrowth = 1.25f; // MeshLODGenerator.cpp, kMaxBoxGrowth
    Vector<ContinuationCase> cases(std::begin(kContinuationCases), std::end(kContinuationCases));
    cases.push_back({"leaves", MakeLeavesThatFitTheBoxOnce, true});
    for (const ContinuationCase& meshCase : cases) {
        Mesh mesh = meshCase.Make();
        TestUtils::SetLevelZeroBox(mesh);
        GenerateMeshLODsInto(mesh);
        ASSERT_GT(mesh.ContinuationLODCount, 0u) << meshCase.Name << " must continue";
        const MeshLODGeometry geometry = ResolveMeshLODGeometry(mesh);
        ASSERT_EQ(geometry.LevelCount, mesh.LODCount()) << meshCase.Name;
        const float sphereGrowth = geometry.Bounds.Radius() / geometry.ReferenceBounds.Radius();
        if (meshCase.FitsLevelZeroBox)
            EXPECT_NEAR(sphereGrowth, 1.0f, kRoundingTolerance) << meshCase.Name;
        else
            EXPECT_GT(sphereGrowth, 1.0f + kRoundingTolerance) << meshCase.Name << " fits its box";
        EXPECT_LE(sphereGrowth, kMaxSphereGrowth + kRoundingTolerance) << meshCase.Name;
    }
}

// A chain ends at the first level whose parts cannot cover as much as the last configured level at the largest scale
// that the generator allows: LOD5 of the card sheet keeps about 12 of 400 cards.
TEST(MeshLODContinuation, AChainEndsWhereTheScaleLimitCannotKeepTheCoverage) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    const Mesh sheet = MakeCardSheet();
    const MeshLODs lods = GenerateMeshLODs(sheet, {});
    ASSERT_GE(lods.LodCount(), MeshLODConfig::kMaxLODs);
    EXPECT_LE(lods.ContinuationLevelCount, 1u)
        << "level " << lods.LodCount() - 1u << " covers " << CoverageOfLevel(sheet, lods, lods.LodCount() - 1u)
        << " of LOD0, the last configured level "
        << CoverageOfLevel(sheet, lods, MeshLODConfig::kMaxLODs - 1u);
}

// A leaf that grows past LOD0's box moves back into it and keeps its shape: a leaf cut off at the box would look
// clipped. Only a leaf that a seam holds in place, or that is longer than the box, stops at the faces.
TEST(MeshLODContinuation, AGrownPartMovesIntoTheBoxAndKeepsItsShape) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    constexpr size_t kLeafVertices = 17u * 3u; // MakeLeaves
    constexpr float kFaceTolerance = 1e-3f;    // meters, wider than the seam rule's band of a 0.3 m box
    constexpr float kShapeTolerance = 1e-3f;   // of the ratio of two edge scales
    uint32 leavesAtAFace = 0;
    for (const uint32 seed : {3u, 19u, 27u}) {
        Mesh leaves = MakeLeaves(seed);
        TestUtils::SetLevelZeroBox(leaves);
        AddIndexColors(leaves);
        const auto touchesTheBox = [&leaves](const Vertex& vertex) {
            for (size_t axis = 0; axis < 3; ++axis)
                if (vertex.Position[axis] - leaves.MinBounds[axis] < kFaceTolerance ||
                    leaves.MaxBounds[axis] - vertex.Position[axis] < kFaceTolerance)
                    return true;
            return false;
        };
        const MeshLODs lods = GenerateMeshLODs(leaves, {});
        for (uint32 level = MeshLODConfig::kMaxLODs; level < lods.LodCount(); ++level) {
            const Vector<Vertex>& vertices = lods.LodVertices[level];
            for (size_t leafStart = 0; leafStart < leaves.Vertices.size(); leafStart += kLeafVertices) {
                const auto leaf = leaves.Vertices.begin() + static_cast<std::ptrdiff_t>(leafStart);
                if (std::any_of(leaf, leaf + kLeafVertices, touchesTheBox))
                    continue; // a seam holds this leaf
                float smallestScale = std::numeric_limits<float>::max();
                float largestScale = 0.0f;
                bool atAFace = false;
                for (size_t corner = 0; corner < lods.LodIndices[level].size(); ++corner) {
                    const uint32 from = lods.LodIndices[level][corner];
                    const uint32 to = lods.LodIndices[level][corner % 3u == 2u ? corner - 2u : corner + 1u];
                    const size_t sourceFrom = SourceVertex(lods.LodColor0[level], from);
                    const size_t sourceTo = SourceVertex(lods.LodColor0[level], to);
                    if (sourceFrom < leafStart || sourceFrom >= leafStart + kLeafVertices)
                        continue;
                    const float scale = (PositionOf(vertices[to]) - PositionOf(vertices[from])).Length() /
                                        (PositionOf(leaves.Vertices[sourceTo]) -
                                         PositionOf(leaves.Vertices[sourceFrom])).Length();
                    smallestScale = std::min(smallestScale, scale);
                    largestScale = std::max(largestScale, scale);
                    atAFace |= touchesTheBox(vertices[from]);
                }
                const float leafHeight = leaf[kLeafVertices - 1u].Position[1] - leaf->Position[1];
                if (largestScale == 0.0f || largestScale * leafHeight > leaves.MaxBounds[1] - leaves.MinBounds[1])
                    continue; // simplified away, or longer than the box
                leavesAtAFace += atAFace ? 1u : 0u;
                EXPECT_LE(largestScale / smallestScale, 1.0f + kShapeTolerance)
                    << "seed " << seed << " level " << level << " leaf " << leafStart / kLeafVertices;
            }
        }
    }
    EXPECT_GT(leavesAtAFace, 0u) << "no leaf reaches the box: the test misses the case";
}

// The seam rule locks the roots of the tuft's blades: open borders on the ground plane, a face of its box. (The stems
// share one root ring, which is no open border.) A continuation level keeps every root at its exact LOD0 position, so
// a far plant stays on the ground and a kit seam does not open.
TEST(MeshLODContinuation, EveryVertexOfAContinuationLevelOnASeamPlaneKeepsItsLevelZeroPosition) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    constexpr size_t kBladeVertices = 40u * 17u * 4u; // MakeTuft adds the blades first
    Mesh tuft = MakeTuft();
    AddIndexColors(tuft);
    const MeshLODs lods = GenerateMeshLODs(tuft, {});
    ASSERT_GT(lods.ContinuationLevelCount, 0u) << "the tuft must continue";
    for (uint32 level = MeshLODConfig::kMaxLODs; level < lods.LodCount(); ++level) {
        const Vector<Vertex>& vertices = lods.LodVertices[level];
        ASSERT_FALSE(vertices.empty()) << "level " << level << " moved no vertex";
        uint32 roots = 0;
        uint32 moved = 0;
        for (size_t vertex = 0; vertex < vertices.size(); ++vertex) {
            const size_t sourceIndex = SourceVertex(lods.LodColor0[level], vertex);
            const Vertex& source = tuft.Vertices[sourceIndex];
            if (sourceIndex >= kBladeVertices || source.Position[1] != 0.0f)
                continue;
            ++roots;
            if (!Mathematics::SameVector(PositionOf(vertices[vertex]), PositionOf(source)))
                ++moved;
        }
        EXPECT_GT(roots, 0u) << "level " << level << " lost its roots";
        EXPECT_EQ(moved, 0u) << "level " << level << ": " << moved << " of " << roots << " roots moved";
    }
}

// A continuation level that grows its parts records at least its distance to LOD0 at the grown positions.
TEST(MeshLODContinuation, AContinuationLevelThatGrowsItsPartsRecordsTheDistanceOfTheGrownPositions) {
    if (!IsMeshLODGenerationAvailable()) GTEST_SKIP() << "meshoptimizer not compiled in";
    // The test's brute-force search and the generator's grid search round differently.
    constexpr float kSearchTolerance = 1e-4f;
    uint32 grownLevels = 0;
    for (const uint32 seed : {3u, 19u, 27u}) {
        const Mesh leaves = MakeLeaves(seed);
        const MeshLODs lods = GenerateMeshLODs(leaves, {});
        ASSERT_GT(lods.ContinuationLevelCount, 0u) << "the leaves of seed " << seed << " must continue";
        for (uint32 level = MeshLODConfig::kMaxLODs; level < lods.LodCount(); ++level) {
            if (lods.LodVertices[level].empty())
                continue;
            const float measured =
                MeasuredDistanceToLevelZero(leaves, lods.LodVertices[level], lods.LodIndices[level]);
            EXPECT_GE(lods.LodErrors[level], measured * (1.0f - kSearchTolerance))
                << "seed " << seed << " level " << level << " (" << lods.TriangleCount(level) << " triangles)";
            ++grownLevels;
        }
    }
    EXPECT_GT(grownLevels, 0u) << "no level grows its parts: the fixture misses the case";
}
