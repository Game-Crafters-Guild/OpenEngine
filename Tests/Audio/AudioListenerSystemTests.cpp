// AudioListenerSystemTests.cpp — listener look is engine +Z (WorldTransform col2).

#include "Audio/AudioTypes.h"
#include "Audio/SpatializerHandedness.h"
#include "AudioListenerSpace.h"
#include "Components/Transform.h"
#include "ECSModules/Audio/Systems/AudioListenerSystem.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <gtest/gtest.h>

using GameEngine::Components::Transform;
using GameEngine::Components::WorldTransform;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Audio::ListenerState;
using GameEngine::Engine::Audio::FillListenerStateFromWorldTransform;

namespace
{

WorldTransform WorldFromLocal(const Transform& local)
{
    WorldTransform wt{};
    wt.Position = local.Position;
    wt.Basis = local.Basis;
    return wt;
}

} // namespace

TEST(AudioListener, DefaultForwardIsPlusZ)
{
    const ListenerState s{};
    EXPECT_EQ(s.Position.X, 0.0);
    EXPECT_EQ(s.Position.Y, 0.0);
    EXPECT_EQ(s.Position.Z, 0.0);
    EXPECT_FLOAT_EQ(s.Forward.x, 0.0f);
    EXPECT_FLOAT_EQ(s.Forward.y, 0.0f);
    EXPECT_FLOAT_EQ(s.Forward.z, 1.0f);
    EXPECT_FLOAT_EQ(s.Up.x, 0.0f);
    EXPECT_FLOAT_EQ(s.Up.y, 1.0f);
    EXPECT_FLOAT_EQ(s.Up.z, 0.0f);
    EXPECT_FLOAT_EQ(s.Velocity.x, 0.0f);
    EXPECT_FLOAT_EQ(s.Velocity.y, 0.0f);
    EXPECT_FLOAT_EQ(s.Velocity.z, 0.0f);
}

TEST(AudioListener, IdentityWorldTransformLooksAlongPlusZ)
{
    const WorldTransform wt{};
    ListenerState s{};
    FillListenerStateFromWorldTransform(wt, s);

    EXPECT_EQ(s.Position.X, 0.0);
    EXPECT_EQ(s.Position.Y, 0.0);
    EXPECT_EQ(s.Position.Z, 0.0);
    EXPECT_NEAR(s.Forward.x, 0.0f, 1e-5f);
    EXPECT_NEAR(s.Forward.y, 0.0f, 1e-5f);
    EXPECT_NEAR(s.Forward.z, 1.0f, 1e-5f);
    EXPECT_NEAR(s.Up.x, 0.0f, 1e-5f);
    EXPECT_NEAR(s.Up.y, 1.0f, 1e-5f);
    EXPECT_NEAR(s.Up.z, 0.0f, 1e-5f);
}

// The position is copied in 64-bit: 300 km out, 14 mm is below the spacing of a 32-bit value.
TEST(AudioListener, TranslatedIdentityKeepsPlusZAndCopiesPositionExactly)
{
    WorldTransform wt{};
    wt.Position = GameEngine::Mathematics::WorldPosition{300000.014, 4.0, 5.0};

    ListenerState s{};
    FillListenerStateFromWorldTransform(wt, s);

    EXPECT_EQ(s.Position.X, 300000.014);
    EXPECT_EQ(s.Position.Y, 4.0);
    EXPECT_EQ(s.Position.Z, 5.0);
    EXPECT_NEAR(s.Forward.x, 0.0f, 1e-5f);
    EXPECT_NEAR(s.Forward.y, 0.0f, 1e-5f);
    EXPECT_NEAR(s.Forward.z, 1.0f, 1e-5f);
}

// Same pin as TransformMathTests.FromTRS_YawPositiveSendsZTowardX: +Y yaw
// sends local +Z toward +X, and the listener must follow that look.
TEST(AudioListener, YawPositiveSendsForwardTowardPlusX)
{
    constexpr float kHalfPi = 1.57079632679f;
    const Quaternion q = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), kHalfPi);
    const Transform local =
        Transform::FromTRS(GameEngine::Mathematics::WorldPosition{1.0, 2.0, 3.0}, q, Vector3(1.0f, 1.0f, 1.0f));
    const WorldTransform wt = WorldFromLocal(local);

    ListenerState s{};
    FillListenerStateFromWorldTransform(wt, s);

    EXPECT_EQ(s.Position.X, 1.0);
    EXPECT_EQ(s.Position.Y, 2.0);
    EXPECT_EQ(s.Position.Z, 3.0);
    EXPECT_NEAR(s.Forward.x, 1.0f, 1e-4f);
    EXPECT_NEAR(s.Forward.y, 0.0f, 1e-4f);
    EXPECT_NEAR(s.Forward.z, 0.0f, 1e-4f);
    EXPECT_NEAR(s.Up.x, 0.0f, 1e-4f);
    EXPECT_NEAR(s.Up.y, 1.0f, 1e-4f);
    EXPECT_NEAR(s.Up.z, 0.0f, 1e-4f);
}

// miniaudio look-at: axisX = cross(look, up), then negate if left-handed.
// Engine +Z look / +Y up / +X offset must pan to the RIGHT ear under LH.
TEST(AudioListener, LhLookAtPutsWorldPlusXOnTheRightEar)
{
    using AudioTestSupport::ListenerSpaceX;
    using GameEngine::Audio::kMiniaudioListenerLeftHanded;
    const Vector3 lookZ(0.0f, 0.0f, 1.0f);
    const Vector3 upY(0.0f, 1.0f, 0.0f);

    const float lh = ListenerSpaceX(lookZ, upY, Vector3(1.0f, 0.0f, 0.0f), true);
    const float rh = ListenerSpaceX(lookZ, upY, Vector3(1.0f, 0.0f, 0.0f), false);
    EXPECT_GT(lh, 0.0f);
    EXPECT_LT(rh, 0.0f);
    EXPECT_NEAR(ListenerSpaceX(lookZ, upY, Vector3(-1.0f, 0.0f, 0.0f), true), -lh, 1e-5f);
    EXPECT_NEAR(ListenerSpaceX(lookZ, upY, Vector3(0.0f, 1.0f, 0.0f), true), 0.0f, 1e-5f);
    // After +Y yaw (look +X), engine right (+X) has gone to world -Z.
    EXPECT_GT(ListenerSpaceX(Vector3(1.0f, 0.0f, 0.0f), upY, Vector3(0.0f, 0.0f, -1.0f), true), 0.0f);
    EXPECT_TRUE(kMiniaudioListenerLeftHanded);
}

// When the look is parallel to up, miniaudio's look-at uses world +X as axisX and then negates it
// for a left-handed listener: world +X goes to the left ear.
TEST(AudioListener, LookParallelToUpPutsWorldPlusXOnTheLeftEarOfALeftHandedListener)
{
    using AudioTestSupport::ListenerSpaceX;
    const Vector3 upY(0.0f, 1.0f, 0.0f);

    EXPECT_NEAR(ListenerSpaceX(upY, upY, Vector3(1.0f, 0.0f, 0.0f), true), -1.0f, 1e-5f);
    EXPECT_NEAR(ListenerSpaceX(upY, upY, Vector3(1.0f, 0.0f, 0.0f), false), 1.0f, 1e-5f);
}
