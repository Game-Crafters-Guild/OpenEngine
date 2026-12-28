#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

#include "GizmoTestCamera.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Components/Rendering/Light.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "SceneView/Gizmos/GizmoUnitCircle.h"
#include "SceneView/SceneViewEvents.h"
#include "SceneView/SceneViewGizmos.h"
#include "SceneView/SceneViewProjection.h"
#include "Types/Color.h"

using GameEngine::Color;
using GameEngine::Editor::SceneTools::BuildBillboardBasis;
using GameEngine::Editor::SceneTools::BuildPlaneBasis;
using GameEngine::Editor::SceneTools::ComputeGizmoIconWorldRadius;
using GameEngine::Editor::SceneTools::DrawCircleInto;
using GameEngine::Editor::SceneTools::DrawWireEllipsoid;
using GameEngine::Editor::SceneTools::GetGizmoLineGroups;
using GameEngine::Editor::SceneTools::GetGizmoTriangleGroups;
using GameEngine::Editor::SceneTools::GizmoLineBatch;
using GameEngine::Editor::SceneTools::GizmoPoint;
using GameEngine::Editor::SceneTools::GizmoIconPickSphere;
using GameEngine::Editor::SceneTools::GizmoRay;
using GameEngine::Editor::SceneTools::GizmoRenderContext;
using GameEngine::Editor::SceneTools::PickNearestGizmoIcon;
using GameEngine::Editor::SceneTools::ReleaseGizmoGroups;
using GameEngine::Editor::SceneTools::ResetGizmoLineGroups;
using GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups;
using GameEngine::Editor::TestStubs::MakeGizmoTestCamera;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Rendering::CameraId;
using GameEngine::Rendering::ViewId;

namespace
{
constexpr float kEpsilon = 1e-4f;
const std::array<Vector3, 3> kWorldAxes = {Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
                                           Vector3(0.0f, 0.0f, 1.0f)};

// A point at `p` meters from the world origin. The test contexts render from sector (0,0,0), so the drawn
// frame is the world frame and the point keeps the bits of `p`.
GizmoPoint At(const GizmoRenderContext& context, const Vector3& p)
{
    return context.ToDrawFrame(WorldPosition::FromVector3(p));
}

// A ray from the origin down +Z.
GizmoRay RayAlongZ()
{
    GizmoRay ray;
    ray.origin = Vector3(0.0f, 0.0f, 0.0f);
    ray.direction = Vector3(0.0f, 0.0f, 1.0f);
    return ray;
}

void ExpectOrthonormalFacing(const Vector3& pos, const Vector3& camPos)
{
    Vector3 right;
    Vector3 up;
    BuildBillboardBasis(camPos - pos, right, up);

    const Vector3 toCam = (camPos - pos).Normalize();

    EXPECT_NEAR(right.Length(), 1.0f, kEpsilon);
    EXPECT_NEAR(up.Length(), 1.0f, kEpsilon);
    EXPECT_NEAR(Vector3::Dot(right, up), 0.0f, kEpsilon);
    EXPECT_NEAR(Vector3::Dot(right, toCam), 0.0f, kEpsilon);
    EXPECT_NEAR(Vector3::Dot(up, toCam), 0.0f, kEpsilon);
    // right x up points at the camera, so the icon is never drawn mirrored.
    EXPECT_NEAR(Vector3::Dot(Vector3::Cross(right, up), toCam), 1.0f, kEpsilon);
}

// The bit of the box corner a vertex sits on. Corners are numbered like
// Mathematics::AABB::Corners: bit 0 of the index selects +X, bit 1 +Y and bit 2 +Z.
uint32_t BoxCornerBit(const Vector3& vertex, const Vector3& center)
{
    uint32_t cornerIndex = 0u;
    for (int axis = 0; axis < 3; ++axis)
    {
        if (vertex[axis] > center[axis])
        {
            cornerIndex |= 1u << axis;
        }
    }
    return 1u << cornerIndex;
}
} // namespace

TEST(SceneViewGizmoHelpersTests, BillboardBasisFacesTheCamera)
{
    ExpectOrthonormalFacing(Vector3(1.0f, 2.0f, 3.0f), Vector3(-4.0f, 5.0f, -6.0f));
}

TEST(SceneViewGizmoHelpersTests, BillboardBasisStaysOrthonormalLookingStraightDown)
{
    ExpectOrthonormalFacing(Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 10.0f, 0.0f));
}

TEST(SceneViewGizmoHelpersTests, IconRadiusIsAFixedFractionOfTheOrthoHeight)
{
    const Vector3 pos(0.0f, 0.0f, 0.0f);
    const Vector3 farCam(0.0f, 0.0f, -1000.0f);
    const Vector3 nearCam(0.0f, 0.0f, -1.0f);
    // Ortho ignores camera distance: the icon keeps its on-screen size at every zoom.
    EXPECT_FLOAT_EQ(ComputeGizmoIconWorldRadius(pos - farCam, 10.0f),
                    ComputeGizmoIconWorldRadius(pos - nearCam, 10.0f));
    EXPECT_FLOAT_EQ(ComputeGizmoIconWorldRadius(pos - nearCam, 20.0f),
                    2.0f * ComputeGizmoIconWorldRadius(pos - nearCam, 10.0f));
}

TEST(SceneViewGizmoHelpersTests, IconRadiusScalesWithDistanceWithinClamps)
{
    const Vector3 pos(0.0f, 0.0f, 0.0f);
    const float r10 = ComputeGizmoIconWorldRadius(pos - Vector3(0.0f, 0.0f, -10.0f), 0.0f);
    const float r20 = ComputeGizmoIconWorldRadius(pos - Vector3(0.0f, 0.0f, -20.0f), 0.0f);
    EXPECT_NEAR(r20, 2.0f * r10, kEpsilon);

    // Clamped at both ends: an icon never collapses to a dot or fills the view.
    const float minRadius = ComputeGizmoIconWorldRadius(pos - Vector3(0.0f, 0.0f, 0.0f), 0.0f);
    const float maxRadius = ComputeGizmoIconWorldRadius(pos - Vector3(0.0f, 0.0f, -1.0e6f), 0.0f);
    EXPECT_GT(minRadius, 0.0f);
    EXPECT_LT(minRadius, r10);
    EXPECT_FLOAT_EQ(minRadius, ComputeGizmoIconWorldRadius(pos - Vector3(0.0f, 0.0f, -0.001f), 0.0f));
    EXPECT_GT(maxRadius, r20);
    EXPECT_FLOAT_EQ(maxRadius, ComputeGizmoIconWorldRadius(pos - Vector3(0.0f, 0.0f, -2.0e6f), 0.0f));
}

TEST(SceneViewGizmoHelpersTests, CircleEmitsOneLinePerSegmentOnTheEllipse)
{
    const ViewId viewId = 7;
    ResetGizmoLineGroups(viewId);
    GizmoRenderContext context(viewId, CameraId{1}, MakeGizmoTestCamera());

    constexpr int kSegments = 12;
    const Vector3 center(1.0f, 2.0f, 3.0f);
    {
        GizmoLineBatch batch(context, Color(1.0f, 1.0f, 1.0f, 1.0f), 1.0f);
        DrawCircleInto(batch, At(context, center), Vector3(1.0f, 0.0f, 0.0f), 2.0f, Vector3(0.0f, 0.0f, 1.0f), 0.5f,
                       kSegments);
    }

    const auto* groups = GetGizmoLineGroups(viewId);
    ASSERT_NE(groups, nullptr);
    ASSERT_EQ(groups->size(), 1u);
    const std::vector<float>& v = groups->front().vertices;
    ASSERT_EQ(v.size(), static_cast<size_t>(kSegments) * 6u);

    for (size_t i = 0; i < v.size(); i += 3)
    {
        // Every endpoint lies on the ellipse x^2/2^2 + z^2/0.5^2 = 1 in the plane y = 2.
        const float x = (v[i + 0] - center.x) / 2.0f;
        const float z = (v[i + 2] - center.z) / 0.5f;
        EXPECT_NEAR(v[i + 1], center.y, kEpsilon);
        EXPECT_NEAR(x * x + z * z, 1.0f, 1e-3f);
    }
    // The outline closes: the last line ends where the first begins.
    EXPECT_NEAR(v[v.size() - 3], v[0], kEpsilon);
    EXPECT_NEAR(v[v.size() - 2], v[1], kEpsilon);
    EXPECT_NEAR(v[v.size() - 1], v[2], kEpsilon);

    ResetGizmoLineGroups(viewId);
}

TEST(SceneViewGizmoHelpersTests, WireEllipsoidDrawsThreeRingsOnItsSurface)
{
    const ViewId viewId = 8;
    ResetGizmoLineGroups(viewId);
    GizmoRenderContext context(viewId, CameraId{1}, MakeGizmoTestCamera());

    constexpr int kSegments = 12;
    const Vector3 center(1.0f, 2.0f, 3.0f);
    const Vector3 radii(2.0f, 0.5f, 1.5f);
    DrawWireEllipsoid(context, At(context, center), Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
                      Vector3(0.0f, 0.0f, 1.0f), radii, Color(1.0f, 1.0f, 1.0f, 1.0f), 1.0f, kSegments);

    const auto* groups = GetGizmoLineGroups(viewId);
    ASSERT_NE(groups, nullptr);
    ASSERT_EQ(groups->size(), 1u);
    const std::vector<float>& v = groups->front().vertices;
    ASSERT_EQ(v.size(), 3u * static_cast<size_t>(kSegments) * 6u);

    // The rings lie in the (X, Y), (Y, Z) and (Z, X) planes, in that order, so each
    // keeps the centre's coordinate on its missing axis: Z, then X, then Y.
    constexpr size_t kMissingAxis[3] = {2u, 0u, 1u};
    const size_t floatsPerRing = static_cast<size_t>(kSegments) * 6u;
    for (size_t i = 0; i < v.size(); i += 3)
    {
        const float x = (v[i + 0] - center.x) / radii.x;
        const float y = (v[i + 1] - center.y) / radii.y;
        const float z = (v[i + 2] - center.z) / radii.z;
        EXPECT_NEAR(x * x + y * y + z * z, 1.0f, 1e-3f) << "endpoint " << i / 3;

        const size_t missingAxis = kMissingAxis[i / floatsPerRing];
        EXPECT_NEAR(v[i + missingAxis], center[missingAxis], kEpsilon)
            << "ring " << i / floatsPerRing << " endpoint " << i / 3;
    }

    ResetGizmoLineGroups(viewId);
}

// DrawWireSphere is the wire ellipsoid on the world axes with equal radii: the same
// rings, in the same planes, at the same segment count, in one batch.
TEST(SceneViewGizmoHelpersTests, WireSphereIsTheWireEllipsoidOnTheWorldAxes)
{
    const ViewId sphereViewId = 11;
    const ViewId ellipsoidViewId = 12;
    ResetGizmoLineGroups(sphereViewId);
    ResetGizmoLineGroups(ellipsoidViewId);
    GizmoRenderContext sphereContext(sphereViewId, CameraId{1}, MakeGizmoTestCamera());
    GizmoRenderContext ellipsoidContext(ellipsoidViewId, CameraId{1}, MakeGizmoTestCamera());

    const Vector3 center(1.0f, 2.0f, 3.0f);
    const float radius = 1.5f;
    const Color color(1.0f, 1.0f, 1.0f, 1.0f);
    sphereContext.DrawWireSphere(At(sphereContext, center), radius, color);
    DrawWireEllipsoid(ellipsoidContext, At(ellipsoidContext, center), Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
                      Vector3(0.0f, 0.0f, 1.0f), Vector3(radius, radius, radius), color, 1.0f);

    const auto* sphereGroups = GetGizmoLineGroups(sphereViewId);
    const auto* ellipsoidGroups = GetGizmoLineGroups(ellipsoidViewId);
    ASSERT_NE(sphereGroups, nullptr);
    ASSERT_NE(ellipsoidGroups, nullptr);
    ASSERT_EQ(sphereGroups->size(), 1u);
    ASSERT_EQ(ellipsoidGroups->size(), 1u);
    EXPECT_EQ(sphereGroups->front().vertices, ellipsoidGroups->front().vertices);

    ResetGizmoLineGroups(sphereViewId);
    ResetGizmoLineGroups(ellipsoidViewId);
}

// The solid box is 12 triangles, each on one of the 6 box planes and wound so
// (b - a) x (c - a) points out of the box. The areas on each plane add up to the
// face area, and each plane holds exactly two triangles that share exactly two
// corners, and those two corners differ on two axes. The pair therefore meets on
// the face diagonal and covers the whole face.
TEST(SceneViewGizmoHelpersTests, SolidBoxPutsTwoOutwardTrianglesOnEachFace)
{
    const ViewId viewId = 9;
    ResetGizmoTriangleGroups(viewId);
    GizmoRenderContext context(viewId, CameraId{1}, MakeGizmoTestCamera());

    const Vector3 center(1.0f, 2.0f, 3.0f);
    const Vector3 halfExtents(0.5f, 1.0f, 2.0f);
    context.DrawSolidOrientedBox(At(context, center), halfExtents, kWorldAxes, Color(1.0f, 1.0f, 1.0f, 1.0f));

    const auto* groups = GetGizmoTriangleGroups(viewId);
    ASSERT_NE(groups, nullptr);
    ASSERT_EQ(groups->size(), 1u);
    const std::vector<float>& v = groups->front().vertices;
    ASSERT_EQ(v.size(), 12u * 9u);

    // faceArea[axis][side]: summed triangle area on the plane at center -/+ halfExtents.
    float faceArea[3][2] = {};
    // faceTriangleCorners[axis][side]: one mask of BoxCornerBit values per triangle on that plane.
    std::vector<uint32_t> faceTriangleCorners[3][2];
    for (size_t t = 0; t < v.size(); t += 9)
    {
        const Vector3 a(v[t + 0], v[t + 1], v[t + 2]);
        const Vector3 b(v[t + 3], v[t + 4], v[t + 5]);
        const Vector3 c(v[t + 6], v[t + 7], v[t + 8]);
        const Vector3 normal = Vector3::Cross(b - a, c - a);

        int planeAxis = -1;
        int planeSide = 0;
        for (int axis = 0; axis < 3; ++axis)
        {
            for (int side = 0; side < 2; ++side)
            {
                const float plane = center[axis] + (side == 0 ? -halfExtents[axis] : halfExtents[axis]);
                if (std::fabs(a[axis] - plane) < kEpsilon && std::fabs(b[axis] - plane) < kEpsilon &&
                    std::fabs(c[axis] - plane) < kEpsilon)
                {
                    planeAxis = axis;
                    planeSide = side;
                }
            }
        }
        ASSERT_GE(planeAxis, 0) << "triangle " << t / 9 << " is not on a box face";
        const float outward = planeSide == 0 ? -1.0f : 1.0f;
        EXPECT_GT(normal[planeAxis] * outward, 0.0f) << "triangle " << t / 9 << " faces into the box";
        faceArea[planeAxis][planeSide] += 0.5f * normal.Length();
        faceTriangleCorners[planeAxis][planeSide].push_back(BoxCornerBit(a, center) | BoxCornerBit(b, center) |
                                                            BoxCornerBit(c, center));
    }

    for (int axis = 0; axis < 3; ++axis)
    {
        const float expectedArea =
            4.0f * halfExtents[(axis + 1) % 3] * halfExtents[(axis + 2) % 3];
        EXPECT_NEAR(faceArea[axis][0], expectedArea, kEpsilon) << "axis " << axis << " min face";
        EXPECT_NEAR(faceArea[axis][1], expectedArea, kEpsilon) << "axis " << axis << " max face";

        for (int side = 0; side < 2; ++side)
        {
            const std::vector<uint32_t>& triangles = faceTriangleCorners[axis][side];
            ASSERT_EQ(triangles.size(), 2u) << "axis " << axis << " side " << side;
            const uint32_t shared = triangles[0] & triangles[1];
            ASSERT_EQ(std::popcount(shared), 2) << "axis " << axis << " side " << side
                                                << ": the triangles do not share exactly two corners";
            const uint32_t firstCorner = static_cast<uint32_t>(std::countr_zero(shared));
            const uint32_t secondCorner = static_cast<uint32_t>(std::bit_width(shared) - 1);
            EXPECT_EQ(std::popcount(firstCorner ^ secondCorner), 2)
                << "axis " << axis << " side " << side << ": the shared corners are a face edge, not the diagonal";
        }
    }

    ResetGizmoTriangleGroups(viewId);
}

// The wire box is the 12 distinct box edges: each joins two corners that differ
// on exactly one axis.
TEST(SceneViewGizmoHelpersTests, WireBoxDrawsTheTwelveBoxEdges)
{
    const ViewId viewId = 10;
    ResetGizmoLineGroups(viewId);
    GizmoRenderContext context(viewId, CameraId{1}, MakeGizmoTestCamera());

    const Vector3 center(1.0f, 2.0f, 3.0f);
    const Vector3 halfExtents(0.5f, 1.0f, 2.0f);
    context.DrawWireBox(At(context, center), halfExtents, Color(1.0f, 1.0f, 1.0f, 1.0f));

    const auto* groups = GetGizmoLineGroups(viewId);
    ASSERT_NE(groups, nullptr);
    ASSERT_EQ(groups->size(), 1u);
    const std::vector<float>& v = groups->front().vertices;
    ASSERT_EQ(v.size(), 12u * 6u);

    // An edge is named by its axis and the min/max side of the two other axes.
    std::array<bool, 12> seen{};
    for (size_t e = 0; e < v.size(); e += 6)
    {
        int differingAxis = -1;
        int differingCount = 0;
        for (int axis = 0; axis < 3; ++axis)
        {
            if (std::fabs(v[e + axis] - v[e + 3 + axis]) > kEpsilon)
            {
                differingAxis = axis;
                ++differingCount;
            }
        }
        ASSERT_EQ(differingCount, 1) << "edge " << e / 6 << " is not along one axis";
        EXPECT_NEAR(std::fabs(v[e + differingAxis] - v[e + 3 + differingAxis]), 2.0f * halfExtents[differingAxis],
                    kEpsilon) << "edge " << e / 6;

        const int axisA = (differingAxis + 1) % 3;
        const int axisB = (differingAxis + 2) % 3;
        const int sideA = v[e + axisA] > center[axisA] ? 1 : 0;
        const int sideB = v[e + axisB] > center[axisB] ? 1 : 0;
        const size_t key = static_cast<size_t>(differingAxis * 4 + sideA * 2 + sideB);
        EXPECT_FALSE(seen[key]) << "edge " << e / 6 << " is drawn twice";
        seen[key] = true;
    }

    ResetGizmoLineGroups(viewId);
}

TEST(SceneViewGizmoHelpersTests, IconPickReturnsTheNearestHitIcon)
{
    // Listed far-first, so the nearest hit has to beat an earlier one.
    const GizmoIconPickSphere icons[] = {
        {Vector3(0.0f, 0.0f, 10.0f), 0.5f},
        {Vector3(0.1f, 0.0f, 4.0f), 0.5f},
    };
    const auto picked = PickNearestGizmoIcon(RayAlongZ(), icons);
    ASSERT_TRUE(picked.has_value());
    EXPECT_EQ(*picked, 1u);
}

TEST(SceneViewGizmoHelpersTests, IconPickMissesIconsBesideTheRay)
{
    const GizmoIconPickSphere icons[] = {{Vector3(2.0f, 0.0f, 5.0f), 0.5f}};
    EXPECT_FALSE(PickNearestGizmoIcon(RayAlongZ(), icons).has_value());
}

TEST(SceneViewGizmoHelpersTests, IconPickIgnoresIconsBehindTheRayOrigin)
{
    const GizmoIconPickSphere icons[] = {
        {Vector3(0.0f, 0.0f, -3.0f), 0.5f},
        {Vector3(0.0f, 0.0f, 6.0f), 0.5f},
    };
    const auto picked = PickNearestGizmoIcon(RayAlongZ(), icons);
    ASSERT_TRUE(picked.has_value());
    EXPECT_EQ(*picked, 1u);
}

// A light 300 km out whose x is 15.6 mm from a 32-bit value: a ray 5 mm inside its icon's edge picks it, and a ray
// 5 mm outside does not. The icon center is its exact offset from the anchor, not a 32-bit world value.
namespace
{

// A pointer event from `eye` whose ray passes `light` at `sideOffset` meters to its +x side, at 5 m.
GameEngine::Editor::SceneTools::ScenePointerEvent PointerPastLight(const WorldPosition& eye, const WorldPosition& light,
                                                                   float sideOffset)
{
    using namespace GameEngine;
    Editor::SceneTools::ScenePointerEvent event{};
    event.Anchor = Editor::SceneTools::PointerAnchorOf(eye);
    const Mathematics::Vector3F64 toLight = light.ExactOffsetFrom(eye);
    const Vector3 direction = Vector3(static_cast<float>(toLight.X) + sideOffset, static_cast<float>(toLight.Y),
                                      static_cast<float>(toLight.Z))
                                  .NormalizeOrZero();
    event.Ray = Mathematics::WorldRay{eye, direction};
    event.AnchorRay = GizmoRay{eye - event.Anchor, direction};
    event.CameraOffset = eye - event.Anchor;
    return event;
}

} // namespace

TEST(SceneViewGizmoHelpersTests, AFarLightIconIsPickedAtItsExactCenter)
{
    using namespace GameEngine;
    ECS::World world;
    const WorldPosition light{300000.0156, 2.0, 300000.0};
    const WorldPosition eye{300000.0, 2.0, 299995.0};
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::WorldTransform xf{};
    xf.Position = light;
    world.AddComponentImmediate(entity, xf);
    world.AddComponentImmediate(entity, Components::Light{});

    const float iconRadius = ComputeGizmoIconWorldRadius(Vector3(0.0156f, 0.0f, 5.0f), 0.0f) * 1.1f;
    auto pickable = [](ECS::EntityHandle) { return true; };
    EXPECT_EQ(Editor::SceneTools::PickLightOrProbeIcon(world, PointerPastLight(eye, light, iconRadius - 0.005f), 0.0f,
                                                       false, pickable),
              entity);
    EXPECT_FALSE(Editor::SceneTools::PickLightOrProbeIcon(world, PointerPastLight(eye, light, iconRadius + 0.005f),
                                                          0.0f, false, pickable)
                     .IsValid());
}

// A thick line is one instance with its two ends; its vertex stage makes the quad (GizmoInstanceShaderTests). A line at
// the thin limit and a context with no camera draw a plain line, and a line with no length draws nothing.
TEST(SceneViewGizmoHelpersTests, AThickLineIsOneInstanceAndAThinOneAPlainLine)
{
    using GameEngine::Editor::SceneTools::DrawThickLine;
    const ViewId viewId{21};
    ResetGizmoLineGroups(viewId);
    ResetGizmoTriangleGroups(viewId);
    const WorldPosition camera{0.0, 0.0, -10.0};
    GizmoRenderContext context(viewId, CameraId{21}, MakeGizmoTestCamera(camera), &camera);
    const Color color(1.0f, 0.5f, 0.25f, 1.0f);
    const GizmoPoint a = At(context, Vector3(-1.0f, 0.0f, 0.0f));
    const GizmoPoint b = At(context, Vector3(1.0f, 0.0f, 0.0f));

    DrawThickLine(context, a, a, color, 2.0f);
    EXPECT_EQ(GetGizmoTriangleGroups(viewId), nullptr) << "a line with no length drew";
    DrawThickLine(context, a, b, color, 2.0f, /*constantScreenSpaceWidth=*/false);
    ASSERT_NE(GetGizmoTriangleGroups(viewId), nullptr);
    ASSERT_EQ(GetGizmoTriangleGroups(viewId)->front().ThickLines.size(), 1u);
    const auto& line = GetGizmoTriangleGroups(viewId)->front().ThickLines.front();
    EXPECT_FLOAT_EQ(line.From.x, -1.0f);
    EXPECT_FLOAT_EQ(line.To.x, 1.0f);
    EXPECT_FLOAT_EQ(line.HalfWidth, 0.02f) << "a world thickness of 2 is 0.02 m of half width";
    EXPECT_FLOAT_EQ(line.DistancePower, 0.0f);
    EXPECT_EQ(GetGizmoLineGroups(viewId), nullptr) << "the thick line also drew a plain one";

    DrawThickLine(context, a, b, color, 1.0f);
    ASSERT_NE(GetGizmoLineGroups(viewId), nullptr);
    EXPECT_EQ(GetGizmoLineGroups(viewId)->front().vertices.size(), 6u);

    const ViewId noCameraView{22};
    ResetGizmoLineGroups(noCameraView);
    GizmoRenderContext noCamera(noCameraView, CameraId{22}, MakeGizmoTestCamera());
    DrawThickLine(noCamera, a, b, color, 2.0f);
    ASSERT_NE(GetGizmoLineGroups(noCameraView), nullptr);
    EXPECT_EQ(GetGizmoTriangleGroups(noCameraView), nullptr);
    ResetGizmoLineGroups(viewId);
    ResetGizmoTriangleGroups(viewId);
    ResetGizmoLineGroups(noCameraView);
}

// Every circle reads the same stored points: asking again computes none, and the last point closes the circle exactly.
TEST(SceneViewGizmoHelpersTests, AUnitCircleIsBuiltOnceAndCloses)
{
    using GameEngine::Editor::SceneTools::UnitCircle;
    const auto circle = UnitCircle(32);
    ASSERT_EQ(circle.size(), 33u);
    const auto other = UnitCircle(7);
    EXPECT_EQ(other.size(), 8u);
    EXPECT_EQ(UnitCircle(32).data(), circle.data()) << "the circle was built again";
    EXPECT_EQ(circle.front().x, circle.back().x);
    EXPECT_EQ(circle.front().y, circle.back().y);
    for (std::size_t i = 0; i < circle.size(); ++i)
        EXPECT_NEAR(circle[i].x * circle[i].x + circle[i].y * circle[i].y, 1.0f, 1e-6f) << "point " << i;
    EXPECT_NEAR(circle[8].x, 0.0f, 1e-6f);
    EXPECT_NEAR(circle[8].y, 1.0f, 1e-6f);
}

TEST(SceneViewGizmoHelpersTests, PlaneBasisSeedsFromWorldUpUnlessTheNormalIsNearVertical)
{
    Vector3 u;
    Vector3 v;

    BuildPlaneBasis(Vector3(0.0f, 0.0f, -1.0f), u, v);
    EXPECT_FLOAT_EQ(u.x, -1.0f);
    EXPECT_FLOAT_EQ(u.y, 0.0f);
    EXPECT_FLOAT_EQ(u.z, 0.0f);
    EXPECT_FLOAT_EQ(v.x, 0.0f);
    EXPECT_FLOAT_EQ(v.y, 1.0f);
    EXPECT_FLOAT_EQ(v.z, 0.0f);

    // Looking straight down: world up is parallel to the normal, so world X seeds.
    BuildPlaneBasis(Vector3(0.0f, -1.0f, 0.0f), u, v);
    EXPECT_FLOAT_EQ(u.x, 0.0f);
    EXPECT_FLOAT_EQ(u.y, 0.0f);
    EXPECT_FLOAT_EQ(u.z, -1.0f);
    EXPECT_FLOAT_EQ(v.x, 1.0f);
    EXPECT_FLOAT_EQ(v.y, 0.0f);
    EXPECT_FLOAT_EQ(v.z, 0.0f);
}

// A view keeps the vertex streams of its last frame for the next frame. A released view starts
// again with empty streams; a view that is still open keeps its streams.
TEST(SceneViewGizmoHelpersTests, AReleasedViewDropsItsGizmoStreamsAndAnOpenViewKeepsThem)
{
    const ViewId closedView = 9101;
    const ViewId openView = 9102;
    const Color white(1.0f, 1.0f, 1.0f, 1.0f);
    const Vector3 origin(0.0f, 0.0f, 0.0f);
    const Vector3 unit(1.0f, 1.0f, 1.0f);

    std::size_t peakLineFloats = 0;
    std::size_t peakTriangleFloats = 0;
    for (const ViewId viewId : {closedView, openView})
    {
        ResetGizmoLineGroups(viewId);
        ResetGizmoTriangleGroups(viewId);
        GizmoRenderContext context(viewId, CameraId{1}, MakeGizmoTestCamera());
        for (int i = 0; i < 256; ++i)
        {
            context.DrawColoredLine(At(context, origin), At(context, unit), white);
            context.DrawSolidOrientedBox(At(context, origin), unit, kWorldAxes, white);
        }
        ASSERT_NE(GetGizmoLineGroups(viewId), nullptr);
        ASSERT_NE(GetGizmoTriangleGroups(viewId), nullptr);
        peakLineFloats = GetGizmoLineGroups(viewId)->front().vertices.size();
        peakTriangleFloats = GetGizmoTriangleGroups(viewId)->front().vertices.size();
        ResetGizmoLineGroups(viewId);
        ResetGizmoTriangleGroups(viewId);
    }

    ReleaseGizmoGroups(closedView);

    for (const ViewId viewId : {closedView, openView})
    {
        GizmoRenderContext context(viewId, CameraId{1}, MakeGizmoTestCamera());
        context.DrawColoredLine(At(context, origin), At(context, unit), white);
        context.DrawSolidOrientedBox(At(context, origin), unit, kWorldAxes, white);
        ASSERT_NE(GetGizmoLineGroups(viewId), nullptr);
        ASSERT_NE(GetGizmoTriangleGroups(viewId), nullptr);
    }
    EXPECT_LT(GetGizmoLineGroups(closedView)->front().vertices.capacity(), peakLineFloats);
    EXPECT_LT(GetGizmoTriangleGroups(closedView)->front().vertices.capacity(), peakTriangleFloats);
    EXPECT_GE(GetGizmoLineGroups(openView)->front().vertices.capacity(), peakLineFloats);
    EXPECT_GE(GetGizmoTriangleGroups(openView)->front().vertices.capacity(), peakTriangleFloats);
}
