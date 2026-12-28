// The widest patch of LOD0's visible surface that a level does not draw: its measure (MeshLevelViews.h), and the levels
// that the LOD generator prices with it.

#include "Assets/MeshLODGenerator.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3.h"
#include "MeshLevelViews.h"
#include "MeshLevelZeroBox.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/DisjointSets.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <numbers>
#include <ostream>
#include <span>
#include <string>

using namespace GameEngine;
using Mathematics::Vector3;

namespace {

constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;

uint32 AddVertex(Mesh& mesh, const Vector3& position, const Vector3& normal) {
    Vertex vertex{};
    for (size_t axis = 0; axis < 3; ++axis) {
        vertex.Position[axis] = position[axis];
        vertex.Normal[axis] = normal[axis];
    }
    mesh.Vertices.push_back(vertex);
    return static_cast<uint32>(mesh.Vertices.size()) - 1u;
}

// A rectangle of its own whose front faces along right x up.
void AddPlate(Mesh& mesh, const Vector3& center, const Vector3& halfRight, const Vector3& halfUp) {
    const Vector3 normal = Vector3::Cross(halfRight, halfUp).NormalizeOrZero();
    const uint32 base = AddVertex(mesh, center - halfRight - halfUp, normal);
    AddVertex(mesh, center + halfRight - halfUp, normal);
    AddVertex(mesh, center - halfRight + halfUp, normal);
    AddVertex(mesh, center + halfRight + halfUp, normal);
    mesh.Indices.insert(mesh.Indices.end(), {base, base + 1u, base + 2u, base + 1u, base + 3u, base + 2u});
}

void AddBox(Mesh& mesh, const Vector3& center, const Vector3& halfSize) {
    const Vector3 x(halfSize.x, 0.0f, 0.0f);
    const Vector3 y(0.0f, halfSize.y, 0.0f);
    const Vector3 z(0.0f, 0.0f, halfSize.z);
    AddPlate(mesh, center + z, x, y);
    AddPlate(mesh, center - z, x * -1.0f, y);
    AddPlate(mesh, center + x, z * -1.0f, y);
    AddPlate(mesh, center - x, z, y);
    AddPlate(mesh, center + y, x, z * -1.0f);
    AddPlate(mesh, center - y, x, z);
}

// The width of one cell of the views of `mesh`.
float CellSize(const Mesh& mesh) {
    const Mathematics::AABB box = TestUtils::LevelZeroBox(mesh);
    return 1.0f / MakeLevelViewFrame(box.min, box.max).CellsPerUnit;
}

// The measure of one level that shares the vertices of `mesh`. `parts` names the part of each vertex; none is known
// when it is empty.
float MissingPatch(const Mesh& mesh, std::span<const uint32> level, std::span<const uint32> parts = {}) {
    const Mathematics::AABB box = TestUtils::LevelZeroBox(mesh);
    const LevelSurface surface{mesh.Vertices, level, parts};
    return MeasureMissingPatches({mesh.Vertices, mesh.Indices, parts}, std::span(&surface, 1u),
                                 MakeLevelViewFrame(box.min, box.max))[0];
}

} // namespace

TEST(MeshMissingPatch, TheSameSurfaceMissesNothing) {
    Mesh mesh;
    AddBox(mesh, {0.0f, 0.0f, 0.0f}, {10.0f, 20.0f, 5.0f});
    EXPECT_EQ(MissingPatch(mesh, mesh.Indices), 0.0f);
}

// A plate 12 wide, 20 in front of a wall that the level still draws around it.
TEST(MeshMissingPatch, AGonePlateInFrontOfAWallCountsItsWidth) {
    Mesh mesh;
    AddPlate(mesh, {0.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}, {0.0f, 50.0f, 0.0f});
    const Vector<uint32> wall = mesh.Indices;
    AddPlate(mesh, {5.0f, -8.0f, 20.0f}, {6.0f, 0.0f, 0.0f}, {0.0f, 6.0f, 0.0f});
    EXPECT_NEAR(MissingPatch(mesh, wall), 12.0f, 2.0f * CellSize(mesh));
}

// A plate 12 wide that lies 0.2 above one side of a slab: no cell is far behind LOD0, but none shows the plate.
TEST(MeshMissingPatch, AGonePlateOnASurfaceCountsByItsPartFromBothSides) {
    for (const float side : {1.0f, -1.0f}) {
        Mesh mesh;
        AddBox(mesh, {0.0f, 0.0f, 0.0f}, {50.0f, 50.0f, 5.0f});
        const Vector<uint32> slab = mesh.Indices;
        Vector<uint32> parts(mesh.Vertices.size(), 0u);
        AddPlate(mesh, {5.0f, -8.0f, side * 5.2f}, {side * 6.0f, 0.0f, 0.0f}, {0.0f, 6.0f, 0.0f});
        parts.resize(mesh.Vertices.size(), 1u);
        EXPECT_NEAR(MissingPatch(mesh, slab, parts), 12.0f, 2.0f * CellSize(mesh)) << "side " << side;
        EXPECT_LE(MissingPatch(mesh, slab), CellSize(mesh)) << "the depth alone does not see it, side " << side;
    }
}

// One part shows a strip 12 wide on the front of a slab and three beside each other on its back. The level keeps only the
// middle one at the back, so the widest gone patch is one strip wide.
TEST(MeshMissingPatch, APatchDoesNotJoinThePatchOfAnotherSide) {
    const Vector3 halfUp(0.0f, 12.0f, 0.0f);
    Mesh mesh;
    AddBox(mesh, {}, {50.0f, 50.0f, 5.0f});
    Vector<uint32> parts(mesh.Vertices.size(), 0u);
    AddPlate(mesh, {0.0f, 0.0f, -5.2f}, {-6.0f, 0.0f, 0.0f}, halfUp);
    const Vector<uint32> level = mesh.Indices;
    AddPlate(mesh, {0.0f, 0.0f, 5.2f}, {6.0f, 0.0f, 0.0f}, halfUp);
    AddPlate(mesh, {12.0f, 0.0f, -5.2f}, {-6.0f, 0.0f, 0.0f}, halfUp);
    AddPlate(mesh, {-12.0f, 0.0f, -5.2f}, {-6.0f, 0.0f, 0.0f}, halfUp);
    parts.resize(mesh.Vertices.size(), 1u);
    EXPECT_NEAR(MissingPatch(mesh, level, parts), 12.0f, 2.0f * CellSize(mesh));
}

// A mast 2 x 2 wide is 2 * sqrt(2) wide from a corner. Alone against the sky it counts a square four times as wide as
// itself, which it fills by a quarter.
TEST(MeshMissingPatch, AGoneThinPieceThatStandsAloneCountsFourTimesItsWidth) {
    Mesh mesh;
    AddBox(mesh, {0.0f, 0.0f, 0.0f}, {20.0f, 20.0f, 20.0f});
    const Vector<uint32> body = mesh.Indices;
    AddBox(mesh, {0.0f, 35.0f, 0.0f}, {1.0f, 15.0f, 1.0f});
    EXPECT_NEAR(MissingPatch(mesh, body), 4.0f * 2.0f * std::numbers::sqrt2_v<float>, 4.0f * CellSize(mesh));
}

// A strap 4 wide, before a wall, breaks into rests as long as the gaps between them. Each gap counts, not the strap.
// Seen at an angle a gap holds a wider square than along the strap, but none twice as wide.
TEST(MeshMissingPatch, AStrapThatBreaksIntoRestsCountsItsGaps) {
    constexpr float kStrapLength = 48.0f;
    for (const float gap : {2.0f, 4.0f, 12.0f}) {
        Mesh mesh;
        AddPlate(mesh, {0.0f, 0.0f, -20.0f}, {50.0f, 0.0f, 0.0f}, {0.0f, 50.0f, 0.0f});
        Vector<uint32> rests = mesh.Indices;
        const uint32 pieces = static_cast<uint32>(kStrapLength / gap);
        for (uint32 piece = 0; piece < pieces; ++piece) {
            const size_t first = mesh.Indices.size();
            const float along = (static_cast<float>(piece) + 0.5f) * gap - 0.5f * kStrapLength;
            AddBox(mesh, {along, 0.0f, 0.0f}, {0.5f * gap, 2.0f, 2.0f});
            if (piece % 2u == 0u)
                rests.insert(rests.end(), mesh.Indices.begin() + static_cast<std::ptrdiff_t>(first), mesh.Indices.end());
        }
        const float patch = MissingPatch(mesh, rests);
        EXPECT_GE(patch, gap - 2.0f * CellSize(mesh)) << "gap " << gap;
        EXPECT_LE(patch, 2.0f * gap + CellSize(mesh)) << "gap " << gap;
    }
}

// A box, and a mast thinner than its move, that move sideways by 3: the level draws the piece again 3 away. The two posts
// beside the piece stay, so a square that has the piece's gap at its border and not in its middle counts nothing.
TEST(MeshMissingPatch, AMoveCountsTwiceItsLength) {
    constexpr float kMove = 3.0f;
    constexpr float kPostGap = 8.0f;
    for (const Vector3& halfSize : {Vector3(20.0f, 20.0f, 20.0f), Vector3(1.0f, 20.0f, 1.0f)}) {
        Mesh mesh;
        AddBox(mesh, {}, halfSize);
        const Vector<uint32> piece = mesh.Indices;
        const uint32 movedBase = static_cast<uint32>(mesh.Vertices.size());
        AddBox(mesh, {kMove, 0.0f, 0.0f}, halfSize);
        Vector<uint32> moved(mesh.Indices.begin() + static_cast<std::ptrdiff_t>(piece.size()), mesh.Indices.end());
        ASSERT_EQ(moved.front(), movedBase);
        mesh.Indices.clear();
        for (const float side : {1.0f, -1.0f})
            AddBox(mesh, {side * (halfSize.x + kPostGap), 0.0f, 0.0f}, {1.0f, 20.0f, 1.0f});
        moved.insert(moved.end(), mesh.Indices.begin(), mesh.Indices.end());
        mesh.Indices.insert(mesh.Indices.end(), piece.begin(), piece.end());
        EXPECT_NEAR(MissingPatch(mesh, moved), 2.0f * kMove, 2.0f * CellSize(mesh)) << "half width " << halfSize.x;
    }
}

#if defined(GE_HAVE_MESHOPTIMIZER)

namespace {

constexpr float kBodyHeight = 100.0f;
constexpr float kBodyRadius = 25.0f;

// The radius of a surface of revolution at `along` (0 to 1 of its height) and `angle`.
using RadiusFunction = std::function<float(float along, float angle)>;

// A surface about the vertical axis through `center`, `height` tall, with a seam of doubled vertices. `bottomRise`
// lifts its lower border at an angle.
void AddTube(Mesh& mesh, const Vector3& center, float height, uint32 sides, uint32 rings, const RadiusFunction& radius,
             const std::function<float(uint32 side)>& bottomRise = [](uint32) { return 0.0f; }) {
    const uint32 base = static_cast<uint32>(mesh.Vertices.size());
    for (uint32 ring = 0; ring <= rings; ++ring) {
        for (uint32 side = 0; side <= sides; ++side) {
            const float angle = kTwoPi * static_cast<float>(side % sides) / static_cast<float>(sides);
            const float rise = bottomRise(side % sides) / height;
            const float along = rise + (1.0f - rise) * static_cast<float>(ring) / static_cast<float>(rings);
            const Vector3 outward(std::cos(angle), 0.0f, std::sin(angle));
            const Vector3 onAxis = center + Vector3(0.0f, (along - 0.5f) * height, 0.0f);
            AddVertex(mesh, onAxis + outward * radius(along, angle), outward);
        }
    }
    for (uint32 ring = 0; ring < rings; ++ring) {
        for (uint32 side = 0; side < sides; ++side) {
            const uint32 low = base + ring * (sides + 1u) + side;
            const uint32 high = low + sides + 1u;
            mesh.Indices.insert(mesh.Indices.end(), {low, high, low + 1u, low + 1u, high, high + 1u});
        }
    }
}

// A radius that waves in both directions, so that the surface costs triangles.
float WavyRadius(float along, float angle) {
    return kBodyRadius + std::sin(12.0f * angle) * std::sin(8.0f * kTwoPi * along);
}

void BindToOneJoint(Mesh& mesh) {
    mesh.Skinned = true;
    mesh.Joints0.assign(mesh.Vertices.size() * 4u, 0u);
    mesh.Weights0.assign(mesh.Vertices.size() * 4u, 0.0f);
    for (size_t vertex = 0; vertex < mesh.Vertices.size(); ++vertex)
        mesh.Weights0[vertex * 4u] = 1.0f;
}

// Eyebrows: thousands of small cards in a strip a little in front of a face.
Mesh MakeCardsAboveASurface() {
    constexpr uint32 kCards = 6000;
    const Vector3 strip(20.0f, 10.0f, 0.5f);
    const Vector3 cardHalfRight(0.6f, 0.0f, 0.0f);
    const Vector3 cardHalfUp(0.0f, 0.2f, 0.0f);
    Mesh mesh;
    AddTube(mesh, {}, kBodyHeight, 96, 80, [](float along, float) {
        return kBodyRadius * (0.75f + 0.25f * std::sin(std::numbers::pi_v<float> * along));
    });
    uint32 state = 7u;
    const auto random = [&state] { // 0 to 1
        state = 1664525u * state + 1013904223u;
        return static_cast<float>(state >> 8u) / 16777216.0f;
    };
    for (uint32 card = 0; card < kCards; ++card) {
        const float x = (random() - 0.5f) * strip.x;
        const float y = (random() - 0.5f) * strip.y;
        AddPlate(mesh, {x, 20.0f + y, kBodyRadius + 1.0f + random() * strip.z}, cardHalfRight, cardHalfUp);
    }
    return mesh;
}

// A braid: a chain of closed beads that hangs in front of a body.
Mesh MakeThinChainOnABody() {
    constexpr uint32 kBeads = 8;
    constexpr float kBeadLength = 9.0f;
    constexpr float kBeadRadius = 2.5f;
    Mesh mesh;
    AddTube(mesh, {}, kBodyHeight, 96, 64, WavyRadius);
    for (uint32 bead = 0; bead < kBeads; ++bead)
        AddTube(mesh, {0.0f, 30.0f - 0.85f * kBeadLength * static_cast<float>(bead), kBodyRadius + 1.0f + kBeadRadius},
                kBeadLength, 8, 6,
                [](float along, float) { return 2.0f * kBeadRadius * std::sqrt(along * (1.0f - along)); });
    return mesh;
}

// A shirt just above a body, its open lower border cut in teeth.
Mesh MakeLayeredBorder() {
    constexpr uint32 kSidesPerTooth = 4;
    constexpr float kToothDepth = 10.0f;
    constexpr float kLayerGap = 0.3f;
    constexpr float kShirtHeight = 50.0f;
    const Vector3 shirtCenter(0.0f, 20.0f, 0.0f);
    Mesh mesh;
    AddTube(mesh, {}, kBodyHeight, 96, 64, WavyRadius);
    AddTube(mesh, shirtCenter, kShirtHeight, 16u * kSidesPerTooth, 24,
            [&](float along, float angle) {
                const float y = shirtCenter.y + (along - 0.5f) * kShirtHeight;
                return WavyRadius(y / kBodyHeight + 0.5f, angle) + kLayerGap;
            },
            [&](uint32 side) { // 0 at the tip of a tooth, kToothDepth between two
                const uint32 step = side % kSidesPerTooth;
                return kToothDepth * static_cast<float>(std::min(step, kSidesPerTooth - step)) * 2.0f / kSidesPerTooth;
            });
    return mesh;
}

// Scales: few cards, each a part of its own that is wide enough to show, just above a smooth body with a waist. A coarse
// body cuts across the waist, so the level keeps the triangles of the scales and hides some scales.
Mesh MakeScalesOnABody() {
    constexpr uint32 kRows = 6;
    constexpr uint32 kColumns = 10;
    constexpr float kRowDistance = 14.0f;
    constexpr float kHalfScale = 4.5f;
    constexpr float kScaleGap = 0.3f;
    constexpr float kWaistDepth = 3.0f;
    const auto radius = [](float along, float) {
        return kBodyRadius - 0.5f * kWaistDepth * (1.0f - std::cos(kTwoPi * along));
    };
    Mesh mesh;
    AddTube(mesh, {}, kBodyHeight, 128, 100, radius);
    for (uint32 scale = 0; scale < kRows * kColumns; ++scale) {
        const float angle = kTwoPi * static_cast<float>(scale % kColumns) / static_cast<float>(kColumns);
        const float y = (static_cast<float>(scale / kColumns) - 0.5f * static_cast<float>(kRows - 1u)) * kRowDistance;
        const float low = radius((y - kHalfScale) / kBodyHeight + 0.5f, angle) + kScaleGap;
        const float high = radius((y + kHalfScale) / kBodyHeight + 0.5f, angle) + kScaleGap;
        const Vector3 outward(std::cos(angle), 0.0f, std::sin(angle));
        AddPlate(mesh, outward * (0.5f * (low + high)) + Vector3(0.0f, y, 0.0f),
                 Vector3(outward.z, 0.0f, -outward.x) * kHalfScale,
                 outward * (0.5f * (high - low)) + Vector3(0.0f, kHalfScale, 0.0f));
    }
    return mesh;
}

// The part of each vertex. The pieces of these meshes share no vertex, and a seam does not divide one.
Vector<uint32> PartsOf(const Mesh& mesh) {
    DisjointSets sets(mesh.Vertices.size());
    for (size_t first = 0; first + 2u < mesh.Indices.size(); first += 3u) {
        sets.Join(mesh.Indices[first], mesh.Indices[first + 1u]);
        sets.Join(mesh.Indices[first], mesh.Indices[first + 2u]);
    }
    Vector<uint32> parts(mesh.Vertices.size());
    for (uint32 vertex = 0; vertex < parts.size(); ++vertex)
        parts[vertex] = sets.Find(vertex);
    return parts;
}

struct SmallPieceCase {
    const char* Name;
    Mesh (*Make)();
    float LastRatio; // of LOD3
};

void PrintTo(const SmallPieceCase& pieces, std::ostream* stream) { *stream << pieces.Name; }

class ASkinnedMeshOfSmallPieces : public ::testing::TestWithParam<SmallPieceCase> {};

INSTANTIATE_TEST_SUITE_P(Pieces, ASkinnedMeshOfSmallPieces,
                         ::testing::Values(SmallPieceCase{"CardsAboveASurface", MakeCardsAboveASurface, 0.10f},
                                           SmallPieceCase{"ThinChainOnABody", MakeThinChainOnABody, 0.02f},
                                           SmallPieceCase{"LayeredBorder", MakeLayeredBorder, 0.02f},
                                           SmallPieceCase{"ScalesOnABody", MakeScalesOnABody, 0.02f}),
                         [](const auto& test) { return std::string(test.param.Name); });

} // namespace

// What the generator records for a level starts it where its widest missing patch spans at most half of the error budget
// of its class, 3.75 pixels, also where its triangles alone would start it nearer. No level of the row starts nearer.
TEST_P(ASkinnedMeshOfSmallPieces, RecordsNoLevelToStartWhereAMissingPatchShows) {
    constexpr uint32 kViewportHeightPx = 1080;
    constexpr float kBudgetPx = Rendering::kDefaultLodErrorBudgetPx * Rendering::kDefaultLodSkinnedBudgetScale;
    constexpr float kPatchBudgetPx = 0.5f * kBudgetPx;
    constexpr float kTolerancePx = 0.05f;
    Mesh mesh = GetParam().Make();
    BindToOneJoint(mesh);
    TestUtils::SetLevelZeroBox(mesh);
    MeshLODConfig config;
    config.TargetRatios[3] = GetParam().LastRatio;
    GenerateMeshLODsInto(mesh, config);
    ASSERT_GE(mesh.LODCount(), 4u);
    ASSERT_TRUE(mesh.ExtraLODVertices.empty()) << "every level must share LOD0's vertices";
    const Vector<uint32> parts = PartsOf(mesh);

    const float sphereDiameter = CellSize(mesh) * static_cast<float>(kLevelViewCells);
    const Mathematics::AABB box = TestUtils::LevelZeroBox(mesh);
    const Vector3 size = box.max - box.min;
    const float extent = std::max({size.x, size.y, size.z});
    const uint32 firstErrorOnly = mesh.LODCount() - mesh.ErrorOnlyLODCount;
    const Rendering::GPUMesh row = Rendering::MeshGPURegistry::BuildSelectionRow(mesh, Rendering::LodSelectionMode::Sse);
    const Engine::Renderer::ViewLodPolicy policy;
    const auto budgets = policy.SseScales(Rendering::LodSelectionMode::Sse, kViewportHeightPx,
                                          Rendering::kDefaultLodErrorBudgetPx, Rendering::kDefaultLodSkinnedBudgetScale);
    float widestAtDensityStartPx = 0.0f;
    for (uint32 level = 1; level < mesh.LODCount(); ++level) {
        const float patch = MissingPatch(mesh, mesh.LODIndices(level), parts);
        const float densityStartPx =
            Rendering::LodDensityDiameterPx(mesh.LODIndices(level - 1u).size() / 3u, policy.GetDensityBudget());
        const float errorStartPx = kBudgetPx * sphereDiameter / (mesh.ExtraLODErrors[level - 1u] * extent);
        const float startPx = level < firstErrorOnly ? std::max(errorStartPx, densityStartPx) : errorStartPx;
        EXPECT_LE(patch / sphereDiameter * startPx, kPatchBudgetPx + kTolerancePx) << "LOD" << level;
        const float rowStartPx = policy.LevelStartDiameterPx(row, level, kViewportHeightPx, budgets);
        EXPECT_GT(rowStartPx, 0.0f) << "LOD" << level << " must start at some size";
        EXPECT_LE(rowStartPx, startPx + kTolerancePx) << "LOD" << level;
        widestAtDensityStartPx = std::max(widestAtDensityStartPx, patch / sphereDiameter * densityStartPx);
    }
    EXPECT_GT(widestAtDensityStartPx, kPatchBudgetPx) << "the fixture must lose a patch that shows, or this proves nothing";
}
#endif // GE_HAVE_MESHOPTIMIZER
