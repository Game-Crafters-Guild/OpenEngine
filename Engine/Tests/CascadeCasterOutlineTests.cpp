// CascadeCasterOutlineTests — the outline of a cascade's readers in light NDC (CascadeCasterOutline.h): the hull of the
// reader points widened by a lookup's reach, cut to the caster rectangle and to five edges, and the cull planes that it
// gives an orthographic light.

#include "Engine/Rendering/CascadeCasterOutline.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Common/Frustum.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Mathematics;
using GameEngine::Engine::Renderer::BuildCascadeCasterOutline;
using GameEngine::Engine::Renderer::CascadeCasterOutline;
using GameEngine::Engine::Renderer::CascadeCasterOutlineHolds;
using GameEngine::Engine::Renderer::WriteCascadeCasterOutlinePlanes;

namespace
{

constexpr float kPi = 3.14159265358979323846f;
const Vector4 kWholeCascade{-1.0f, -1.0f, 1.0f, 1.0f};

// The light-NDC corners of a camera slice as a low sun sees it: a long, skewed quadrilateral of eight points, and an
// eye square at its narrow end. Twelve points, nine of them on the hull.
std::vector<Vector2> SlicePoints()
{
    return {{-0.10f, -0.80f}, {0.05f, -0.82f}, {-0.70f, 0.60f}, {0.75f, 0.55f}, {-0.08f, -0.70f}, {0.04f, -0.71f},
            {-0.50f, 0.30f},  {0.52f, 0.28f},  {-0.03f, -0.90f}, {0.03f, -0.90f}, {0.03f, -0.84f}, {-0.03f, -0.84f}};
}

// The smallest value of any edge of `outline` at `point`: >= 0 inside the outline.
float Inside(const CascadeCasterOutline& outline, const Vector2& point)
{
    float least = std::numeric_limits<float>::infinity();
    for (uint32_t i = 0; i < outline.EdgeCount; ++i)
    {
        const Vector3& edge = outline.Edges[i];
        least = std::min(least, edge.x * point.x + edge.y * point.y + edge.z);
    }
    return least;
}

} // namespace

TEST(CascadeCasterOutline, HoldsEachReaderWidenedByTheReachInFiveEdges)
{
    // The hull has nine edges; the outline keeps five and only grows. Every point within the reach of a reader lies
    // inside, and the far corners of the cascade, which no reader reaches, lie outside.
    constexpr float kReach = 0.05f;
    const std::vector<Vector2> points = SlicePoints();
    const CascadeCasterOutline outline = BuildCascadeCasterOutline(points, kReach, kWholeCascade);
    ASSERT_GT(outline.EdgeCount, 2u);
    EXPECT_LE(outline.EdgeCount, CascadeCasterOutline::kMaxEdges);
    for (const Vector2& point : points)
    {
        for (int step = 0; step < 32; ++step)
        {
            const float angle = 2.0f * kPi * static_cast<float>(step) / 32.0f;
            const Vector2 reached = point + Vector2{std::cos(angle), std::sin(angle)} * kReach;
            EXPECT_GE(Inside(outline, reached), -1.0e-5f) << reached.x << ", " << reached.y;
        }
    }
    for (const Vector2 corner : {Vector2{-1.0f, -1.0f}, Vector2{1.0f, -1.0f}})
        EXPECT_LT(Inside(outline, corner), 0.0f) << corner.x << ", " << corner.y;
}

TEST(CascadeCasterOutline, IsCutToTheCasterRectangle)
{
    // A rectangle narrower than the readers cuts the outline: its sides become edges that no reader bounds. Points
    // that enclose no area give no outline.
    const Vector4 rect{-0.4f, -1.0f, 0.4f, 1.0f};
    const std::vector<Vector2> points = SlicePoints();
    const CascadeCasterOutline outline = BuildCascadeCasterOutline(points, 0.02f, rect);
    ASSERT_GT(outline.EdgeCount, 2u);
    EXPECT_NE(outline.ReaderEdgeMask, (1u << outline.EdgeCount) - 1u) << "no edge came from the rectangle";
    EXPECT_LT(Inside(outline, Vector2{0.6f, 0.4f}), 0.0f) << "a reader outside the rectangle keeps its casters";

    const std::vector<Vector2> line{{-0.5f, -0.5f}, {0.0f, 0.0f}, {0.5f, 0.5f}};
    const CascadeCasterOutline none = BuildCascadeCasterOutline(line, 0.02f, kWholeCascade);
    EXPECT_EQ(none.EdgeCount, 0u);
}

TEST(CascadeCasterOutline, HoldsReadersOnlyWhenTheirReachLiesInsideEachReaderEdge)
{
    // A square widened by 0.1 and cut at x 0.35 holds the square at reach 0.1 and the square moved right (past the cut the
    // footprint planes cull). It holds the square moved down by 0.05 only within the tolerance, or with a rectangle that
    // leaves out the moved part. An empty outline holds every reader; the outline of a longer wedge holds a thin wedge.
    const std::vector<Vector2> square{{-0.3f, -0.3f}, {0.3f, -0.3f}, {0.3f, 0.3f}, {-0.3f, 0.3f}};
    const CascadeCasterOutline outline = BuildCascadeCasterOutline(square, 0.1f, Vector4{-1.0f, -1.0f, 0.35f, 1.0f});
    ASSERT_GT(outline.EdgeCount, 2u);
    std::vector<Vector2> down = square;
    std::vector<Vector2> right = square;
    for (size_t i = 0; i < square.size(); ++i)
    {
        down[i] = square[i] + Vector2{0.0f, -0.05f};
        right[i] = square[i] + Vector2{0.2f, 0.0f};
    }
    EXPECT_TRUE(CascadeCasterOutlineHolds(outline, square, 0.1f, kWholeCascade, 1.0e-5f));
    EXPECT_FALSE(CascadeCasterOutlineHolds(outline, square, 0.12f, kWholeCascade, 1.0e-5f));
    EXPECT_FALSE(CascadeCasterOutlineHolds(outline, down, 0.1f, kWholeCascade, 1.0e-5f));
    EXPECT_TRUE(CascadeCasterOutlineHolds(outline, down, 0.1f, kWholeCascade, 0.06f));
    EXPECT_TRUE(CascadeCasterOutlineHolds(outline, right, 0.1f, kWholeCascade, 1.0e-5f));
    EXPECT_TRUE(CascadeCasterOutlineHolds(outline, down, 0.1f, Vector4{-1.0f, -0.2f, 1.0f, 1.0f}, 1.0e-5f));
    EXPECT_TRUE(CascadeCasterOutlineHolds(CascadeCasterOutline{}, down, 0.1f, kWholeCascade, 0.0f));

    const std::vector<Vector2> wedge{{-0.5f, -0.02f}, {0.5f, 0.0f}, {-0.5f, 0.02f}};
    const std::vector<Vector2> longer{{-0.5f, -0.02f}, {0.52f, 0.0f}, {-0.5f, 0.02f}};
    const CascadeCasterOutline longerOutline = BuildCascadeCasterOutline(longer, 0.1f, kWholeCascade);
    ASSERT_GT(longerOutline.EdgeCount, 2u);
    EXPECT_TRUE(CascadeCasterOutlineHolds(longerOutline, wedge, 0.1f, kWholeCascade, 1.0e-5f));
}

TEST(CascadeCasterOutline, ItsPlanesKeepACasterThatReachesInAndCullOneThatDoesNot)
{
    // An orthographic light 200 m wide looking down: light NDC x is world x / 100 and y is world z / 100, at any
    // height. A caster of radius 1 m whose center lies 0.5 m outside an edge is kept; one 3 m outside is culled, at any
    // height toward the light. The far plane stays as it was.
    const Matrix4x4 lightView = MakeLookAtLH(Vector3{0.0f, 500.0f, 0.0f}, Vector3{0.0f, 0.0f, 0.0f},
                                             Vector3{0.0f, 0.0f, 1.0f});
    const Matrix4x4 lightVP = MakeOrthographicLH_ZO_ReverseZ(-100.0f, 100.0f, -100.0f, 100.0f, 1.0f, 1000.0f) * lightView;
    const std::vector<Vector2> points{{-0.2f, -0.2f}, {0.2f, -0.2f}, {0.2f, 0.2f}, {-0.2f, 0.2f}};
    const CascadeCasterOutline outline = BuildCascadeCasterOutline(points, 0.0f, kWholeCascade);
    ASSERT_EQ(outline.EdgeCount, 4u);
    std::array<Vector4, 6> planes{};
    planes[5] = Vector4{0.0f, 1.0f, 0.0f, 7.0f};
    WriteCascadeCasterOutlinePlanes(outline, lightVP, planes.data());
    EXPECT_EQ(planes[5].w, 7.0f);
    for (const float height : {0.0f, 50.0f, 400.0f})
    {
        SCOPED_TRACE(::testing::Message() << "height " << height);
        EXPECT_TRUE(Rendering::TestSphereFrustum(Vector3{20.5f, height, 0.0f}, 1.0f, planes.data()));
        EXPECT_TRUE(Rendering::TestSphereFrustum(Vector3{0.0f, height, -20.5f}, 1.0f, planes.data()));
        EXPECT_FALSE(Rendering::TestSphereFrustum(Vector3{23.0f, height, 0.0f}, 1.0f, planes.data()));
        EXPECT_FALSE(Rendering::TestSphereFrustum(Vector3{0.0f, height, -23.0f}, 1.0f, planes.data()));
    }
}
