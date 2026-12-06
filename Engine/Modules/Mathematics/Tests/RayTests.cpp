// MakePictureRay: the ray through a point of a picture drawn by a reverse-Z projection, with the
// picture's +Y down and clip +Y at its top edge. TryNormalizeRayCast: the one input rule of a ray cast
// that takes a direction of any length.

#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Ray.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

using GameEngine::Mathematics::Inverse;
using GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ;
using GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ;
using GameEngine::Mathematics::MakePictureRay;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Ray3D;
using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector4;

namespace
{

constexpr float kFovY = 1.0471975512f; // 60 degrees
constexpr float kNear = 0.1f;
constexpr float kFar = 500.0f;
constexpr float kTolerance = 1e-4f;
const Vector2 kPicture(1600.0f, 900.0f);

void ExpectNear(const Vector3& actual, const Vector3& expected, float tolerance, const char* what)
{
    EXPECT_NEAR(actual.x, expected.x, tolerance) << what;
    EXPECT_NEAR(actual.y, expected.y, tolerance) << what;
    EXPECT_NEAR(actual.z, expected.z, tolerance) << what;
}

Matrix4x4 Perspective()
{
    return MakePerspectiveLH_ZO_ReverseZ(kFovY, kPicture.x / kPicture.y, kNear, kFar);
}

} // namespace

TEST(RayTests, ThePictureCenterLooksAlongTheForwardAxisFromTheNearPlane)
{
    const Ray3D ray = MakePictureRay(Inverse(Perspective()), Vector2(800.0f, 450.0f), kPicture);
    ExpectNear(ray.direction, Vector3(0.0f, 0.0f, 1.0f), kTolerance, "direction");
    ExpectNear(ray.origin, Vector3(0.0f, 0.0f, kNear), kTolerance, "origin");
}

TEST(RayTests, PerspectiveCornersFollowTheFrustumEdgesWithTheTopEdgeUp)
{
    const float tanY = std::tan(kFovY * 0.5f);
    const float tanX = tanY * kPicture.x / kPicture.y;
    const Matrix4x4 inverse = Inverse(Perspective());
    struct Corner
    {
        Vector2 point;
        Vector3 edge;
        const char* name;
    };
    const Corner corners[] = {
        {Vector2(0.0f, 0.0f), Vector3(-tanX, tanY, 1.0f), "top-left"},
        {Vector2(kPicture.x, 0.0f), Vector3(tanX, tanY, 1.0f), "top-right"},
        {Vector2(0.0f, kPicture.y), Vector3(-tanX, -tanY, 1.0f), "bottom-left"},
        {Vector2(kPicture.x, kPicture.y), Vector3(tanX, -tanY, 1.0f), "bottom-right"},
    };
    for (const Corner& corner : corners)
    {
        const Ray3D ray = MakePictureRay(inverse, corner.point, kPicture);
        ExpectNear(ray.direction, corner.edge.NormalizeOrZero(), kTolerance, corner.name);
        ExpectNear(ray.origin, corner.edge * kNear, kTolerance, corner.name);
    }
}

TEST(RayTests, OrthographicCornersAreParallelRaysFromTheNearPlaneCorners)
{
    constexpr float kHalfHeight = 5.0f; // meters
    const float halfWidth = kHalfHeight * kPicture.x / kPicture.y;
    const Matrix4x4 inverse =
        Inverse(MakeOrthographicLH_ZO_ReverseZ(-halfWidth, halfWidth, -kHalfHeight, kHalfHeight, kNear, kFar));
    const Ray3D topLeft = MakePictureRay(inverse, Vector2(0.0f, 0.0f), kPicture);
    const Ray3D bottomRight = MakePictureRay(inverse, kPicture, kPicture);
    ExpectNear(topLeft.direction, Vector3(0.0f, 0.0f, 1.0f), kTolerance, "top-left direction");
    ExpectNear(bottomRight.direction, Vector3(0.0f, 0.0f, 1.0f), kTolerance, "bottom-right direction");
    ExpectNear(topLeft.origin, Vector3(-halfWidth, kHalfHeight, kNear), kTolerance, "top-left origin");
    ExpectNear(bottomRight.origin, Vector3(halfWidth, -kHalfHeight, kNear), kTolerance, "bottom-right origin");
}

TEST(RayTests, AProjectedPointLiesOnTheRayThroughItsPixel)
{
    // A camera at (3, 2, -8), turned 30 degrees about Y and 10 degrees down.
    const Quaternion turn = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.5235988f) *
                            Quaternion::FromAxisAngle(Vector3(1.0f, 0.0f, 0.0f), 0.1745329f);
    Matrix4x4 cameraToWorld(glm::mat4_cast(turn.GetGLM()));
    cameraToWorld[3] = glm::vec4(3.0f, 2.0f, -8.0f, 1.0f);
    const Matrix4x4 viewProjection = Perspective() * Inverse(cameraToWorld);
    const Vector3 world(5.0f, 1.0f, 12.0f);

    const Vector4 clip = viewProjection.Transform(Vector4(world, 1.0f));
    const Vector2 pixel((clip.x / clip.w + 1.0f) * 0.5f * kPicture.x, (1.0f - clip.y / clip.w) * 0.5f * kPicture.y);
    const Ray3D ray = MakePictureRay(Inverse(viewProjection), pixel, kPicture);

    // The distance from the point to the ray, within 1 mm at about 22 m.
    const Vector3 toPoint = world - ray.origin;
    const Vector3 closest = ray.origin + ray.direction * Vector3::Dot(toPoint, ray.direction);
    EXPECT_LT((world - closest).Length(), 1e-3f);
    EXPECT_GT(Vector3::Dot(toPoint, ray.direction), 0.0f) << "the point is in front of the camera";
}

TEST(RayTests, ARayCastNormalizesAnyFiniteDirectionAndRefusesTheEdges)
{
    using GameEngine::Mathematics::TryNormalizeRayCast;
    using GameEngine::Mathematics::WorldPosition;
    constexpr float kInfinity = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const WorldPosition origin{5000.0, 0.0, -5.0};

    Vector3 unit(7.0f, 7.0f, 7.0f);
    ASSERT_TRUE(TryNormalizeRayCast(origin, Vector3(0.0f, 0.0f, 2.0f), 10.0f, unit));
    ExpectNear(unit, Vector3(0.0f, 0.0f, 1.0f), kTolerance, "a direction of length 2");
    ASSERT_TRUE(TryNormalizeRayCast(origin, Vector3(0.0f, 1.0e-18f, 0.0f), 10.0f, unit)) << "short, still normal";
    ExpectNear(unit, Vector3(0.0f, 1.0f, 0.0f), kTolerance, "a direction of length 1e-18");
    ASSERT_TRUE(TryNormalizeRayCast(origin, Vector3(1.0e18f, 0.0f, 0.0f), 10.0f, unit)) << "long, still finite";
    ExpectNear(unit, Vector3(1.0f, 0.0f, 0.0f), kTolerance, "a direction of length 1e18");

    const Vector3 kept = unit;
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(0.0f, 0.0f, 0.0f), 10.0f, unit)) << "a zero direction";
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(0.0f, 1.0e-20f, 0.0f), 10.0f, unit)) << "its square underflows";
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(1.0e20f, 0.0f, 0.0f), 10.0f, unit)) << "its square overflows";
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(0.0f, nan, 1.0f), 10.0f, unit)) << "a NaN direction";
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(kInfinity, 0.0f, 0.0f), 10.0f, unit)) << "an infinite direction";
    EXPECT_FALSE(TryNormalizeRayCast(WorldPosition{0.0, std::nan(""), 0.0}, Vector3(0.0f, 0.0f, 1.0f), 10.0f, unit))
        << "a NaN origin";
    EXPECT_FALSE(TryNormalizeRayCast(WorldPosition{std::numeric_limits<double>::infinity(), 0.0, 0.0},
                                     Vector3(0.0f, 0.0f, 1.0f), 10.0f, unit))
        << "an infinite origin";
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(0.0f, 0.0f, 1.0f), 0.0f, unit)) << "no reach";
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(0.0f, 0.0f, 1.0f), -1.0f, unit)) << "a negative reach";
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(0.0f, 0.0f, 1.0f), nan, unit)) << "a NaN reach";
    EXPECT_FALSE(TryNormalizeRayCast(origin, Vector3(0.0f, 0.0f, 1.0f), kInfinity, unit)) << "an infinite reach";
    ExpectNear(unit, kept, 0.0f, "a refused cast writes nothing");
}
