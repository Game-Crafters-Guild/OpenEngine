// Tests for the sun's screen projection (Engine/Rendering/SunScreenProjection.h), which the lens
// flare and the sun glare share to place the sun on screen.

#include <gtest/gtest.h>

#include <bit>
#include <cstdint>
#include <cstring>
#include <optional>

#include "Engine/Rendering/SunScreenProjection.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "TestCameraEye.h"

using GameEngine::Engine::Renderer::ProjectSunDirectionToNdc;
using GameEngine::Engine::Renderer::ProjectToNdc;
using GameEngine::Mathematics::MakeLookAtLH;
using GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ;
using GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Rendering::CameraData;

namespace
{
// An orthographic camera at `eye` that looks along +Z, `halfHeight` meters tall above and below its center.
CameraData OrthographicCameraAt(const WorldPosition& eye, float halfHeight)
{
    const Vector3 eyeF(static_cast<float>(eye.X), static_cast<float>(eye.Y), static_cast<float>(eye.Z));
    CameraData camera{};
    camera.view = MakeLookAtLH(eyeF, eyeF + Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = MakeOrthographicLH_ZO_ReverseZ(-halfHeight, halfHeight, -halfHeight, halfHeight, 0.1f, 5000.0f);
    camera.viewProj = camera.proj * camera.view;
    camera.cameraPos.w = 1.0f; // orthographic
    GameEngine::Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

// A perspective camera at `eye` that looks along +Z: the view translation is -eye in double, as the engine builds it.
CameraData PerspectiveCameraAt(const WorldPosition& eye)
{
    CameraData camera{};
    camera.view = Matrix4x4::Identity();
    camera.view[3][0] = static_cast<float>(-eye.X);
    camera.view[3][1] = static_cast<float>(-eye.Y);
    camera.view[3][2] = static_cast<float>(-eye.Z);
    camera.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 16.0f / 9.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    GameEngine::Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}
} // namespace

// A flare source 300 km out, at a position no fp32 value holds, lands where the same view puts the same offset from
// the eye at the origin. Through a 32-bit point and the full-world viewProj it misses by up to a 31.25 mm step.
TEST(SunScreenProjection, APointFarFromTheOriginProjectsAsAtTheOrigin)
{
    const WorldPosition farEye{300012.37, 6.21, 299980.13};
    const Vector3 offset(0.37f, -0.21f, 2.5f);
    const std::optional<Vector3> nearNdc = ProjectToNdc(PerspectiveCameraAt(WorldPosition{}), WorldPosition{} + offset);
    const std::optional<Vector3> farNdc = ProjectToNdc(PerspectiveCameraAt(farEye), farEye + offset);
    ASSERT_TRUE(nearNdc.has_value());
    ASSERT_TRUE(farNdc.has_value());
    EXPECT_NEAR(farNdc->x, nearNdc->x, 1e-5f);
    EXPECT_NEAR(farNdc->y, nearNdc->y, 1e-5f);
    EXPECT_NEAR(farNdc->z, nearNdc->z, 1e-5f);
}

// In render origin sector (0,0,0) the projection is the point rounded to fp32 through the full-world viewProj, bit for
// bit, for an eye and a point that no fp32 value holds.
TEST(SunScreenProjection, APointNearTheOriginProjectsThroughTheFullWorldViewProjection)
{
    const CameraData camera = PerspectiveCameraAt(WorldPosition{3.37, 1.71, -12.93});
    const WorldPosition point{5.1234567, 2.2, 8.7};
    const std::optional<Vector3> ndc = ProjectToNdc(camera, point);
    ASSERT_TRUE(ndc.has_value());
    const Vector3 rounded = point - WorldPosition{};
    const Matrix4x4& viewProj = camera.viewProj;
    const float cx =
        viewProj[0][0] * rounded.x + viewProj[1][0] * rounded.y + viewProj[2][0] * rounded.z + viewProj[3][0];
    const float cy =
        viewProj[0][1] * rounded.x + viewProj[1][1] * rounded.y + viewProj[2][1] * rounded.z + viewProj[3][1];
    const float cz =
        viewProj[0][2] * rounded.x + viewProj[1][2] * rounded.y + viewProj[2][2] * rounded.z + viewProj[3][2];
    const float cw =
        viewProj[0][3] * rounded.x + viewProj[1][3] * rounded.y + viewProj[2][3] * rounded.z + viewProj[3][3];
    EXPECT_EQ(std::bit_cast<uint32_t>(ndc->x), std::bit_cast<uint32_t>(cx / cw));
    EXPECT_EQ(std::bit_cast<uint32_t>(ndc->y), std::bit_cast<uint32_t>(cy / cw));
    EXPECT_EQ(std::bit_cast<uint32_t>(ndc->z), std::bit_cast<uint32_t>(cz / cw));
}

// An orthographic view (the editor's 2D views) places the sun at a point far along the
// toward-sun direction from the camera. A sun ahead and to the right lands right of center.
TEST(SunScreenProjection, AnOrthographicViewPlacesTheSunOnTheSideItIsOn)
{
    constexpr float kHalfWidth = 2000.0f;
    const Matrix4x4 view = MakeLookAtLH(Vector3(), Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f));
    const Matrix4x4 proj =
        MakeOrthographicLH_ZO_ReverseZ(-kHalfWidth, kHalfWidth, -kHalfWidth, kHalfWidth, 0.1f, 5000.0f);
    const Matrix4x4 viewProj = proj * view;

    CameraData camera{};
    camera.view = view;
    camera.proj = proj;
    camera.viewProj = viewProj;
    camera.cameraPos.w = 1.0f; // orthographic

    const std::optional<Vector3> ndc =
        ProjectSunDirectionToNdc(GameEngine::Tests::TestCameraWithEye(camera), Vector3(0.6f, 0.0f, 0.8f));
    ASSERT_TRUE(ndc.has_value());
    // The sun point is 1000 along the direction: x = 600 of a 2000 half-width.
    EXPECT_NEAR(ndc->x, 0.3f, 1e-5f);
    EXPECT_NEAR(ndc->y, 0.0f, 1e-5f);
    EXPECT_EQ(ndc->z, 0.0f) << "the sun sits on the reverse-Z far plane";
}

// An orthographic view 300 km out, with an eye that is not a 32-bit value, places the sun where the same
// view places it at the origin: the sun point is built from the exact eye relative to the view's sector.
TEST(SunScreenProjection, AnOrthographicViewFarFromTheOriginPlacesTheSunAsAtTheOrigin)
{
    constexpr float kHalfHeight = 25.0f;
    const Vector3 direction = Vector3(0.01f, 0.005f, 1.0f).Normalize();
    const std::optional<Vector3> nearNdc =
        ProjectSunDirectionToNdc(OrthographicCameraAt(WorldPosition{}, kHalfHeight), direction);
    const std::optional<Vector3> farNdc = ProjectSunDirectionToNdc(
        OrthographicCameraAt(WorldPosition{300012.37, 6.21, 299980.13}, kHalfHeight), direction);
    ASSERT_TRUE(nearNdc.has_value());
    ASSERT_TRUE(farNdc.has_value());
    EXPECT_NEAR(farNdc->x, nearNdc->x, 1e-5f);
    EXPECT_NEAR(farNdc->y, nearNdc->y, 1e-5f);
}
