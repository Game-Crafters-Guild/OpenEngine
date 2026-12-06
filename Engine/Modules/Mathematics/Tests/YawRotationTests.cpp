#include "Mathematics/Quaternion.h"
#include "Mathematics/YawRotation.h"

#include <gtest/gtest.h>

using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::ToRadians;
using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::YawRotation;

namespace
{
constexpr float kTolerance = 1.0e-5f;
} // namespace

// ToWorld turns a point of the frame as a quaternion about +Y turns it: at +90 degrees +Z goes to
// +X and +X goes to -Z.
TEST(YawRotation, ToWorldTurnsLikeAQuaternionAboutUp)
{
    for (const float degrees : {-150.0f, -30.0f, 0.0f, 30.0f, 90.0f, 200.0f})
    {
        const Quaternion turn = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), ToRadians(degrees));
        const YawRotation yaw = YawRotation::FromRadians(ToRadians(degrees));
        const Vector3 point(3.0f, 0.0f, -7.0f);
        const Vector3 expected = turn.Rotate(point);
        const Vector2 world = yaw.ToWorld(point.x, point.z);
        EXPECT_NEAR(world.x, expected.x, kTolerance) << degrees << " degrees";
        EXPECT_NEAR(world.y, expected.z, kTolerance) << degrees << " degrees";
    }
}

// ToLocal undoes ToWorld.
TEST(YawRotation, ToLocalIsTheInverseOfToWorld)
{
    const YawRotation yaw = YawRotation::FromRadians(ToRadians(30.0f));
    const Vector2 world = yaw.ToWorld(40.0f, -6.0f);
    const Vector2 local = yaw.ToLocal(world.x, world.y);
    EXPECT_NEAR(local.x, 40.0f, kTolerance);
    EXPECT_NEAR(local.y, -6.0f, kTolerance);
}

// A default turn is no turn: both maps return the offset unchanged.
TEST(YawRotation, TheDefaultIsNoTurn)
{
    const YawRotation none;
    const Vector2 world = none.ToWorld(3.0f, -7.0f);
    const Vector2 local = none.ToLocal(3.0f, -7.0f);
    EXPECT_EQ(world.x, 3.0f);
    EXPECT_EQ(world.y, -7.0f);
    EXPECT_EQ(local.x, 3.0f);
    EXPECT_EQ(local.y, -7.0f);
}
