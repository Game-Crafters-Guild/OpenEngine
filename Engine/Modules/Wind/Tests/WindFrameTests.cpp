// The wind's local frame: level axes on a flat world; on a planet axes on the surface with the flat
// world's handedness, North toward the axis's top pole, and no wind at the poles.

#include "Mathematics/Vector3.h"
#include "Wind/WindFrame.h"

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

void ExpectVectorNear(const Mathematics::Vector3& actual, const Mathematics::Vector3& expected, float tolerance)
{
    EXPECT_NEAR(actual.x, expected.x, tolerance);
    EXPECT_NEAR(actual.y, expected.y, tolerance);
    EXPECT_NEAR(actual.z, expected.z, tolerance);
}

constexpr double kRadius = 6000.0;
const Mathematics::WorldPosition kCenter{100.0, -6000.0, 50.0};

} // namespace

TEST(WindFrame, AFlatWorldIsLevelAndItsHeightIsWorldY)
{
    const Wind::WindLocalAxes axes = Wind::WindFrame().AxesAt({1.0e6, 42.5, -3.0e5});
    ExpectVectorNear(axes.East, {1.0f, 0.0f, 0.0f}, 0.0f);
    ExpectVectorNear(axes.North, {0.0f, 0.0f, 1.0f}, 0.0f);
    ExpectVectorNear(axes.Up, {0.0f, 1.0f, 0.0f}, 0.0f);
    EXPECT_FLOAT_EQ(axes.HeightMeters, 42.5f);
}

// On the equator East is level and turns around the axis, North points along the axis, Up away from the
// center, and East x Up is North as on a flat world.
TEST(WindFrame, OnAPlanetTheAxesFollowTheSurfaceWithTheFlatHandedness)
{
    const Wind::WindFrame planet = Wind::WindFrame::Planet(kCenter, kRadius);
    const Mathematics::WorldPosition equator{kCenter.X, kCenter.Y, kCenter.Z - kRadius - 25.0};
    const Wind::WindLocalAxes axes = planet.AxesAt(equator);
    ExpectVectorNear(axes.Up, {0.0f, 0.0f, -1.0f}, 1.0e-6f);
    ExpectVectorNear(axes.East, {1.0f, 0.0f, 0.0f}, 1.0e-6f);
    ExpectVectorNear(axes.North, {0.0f, 1.0f, 0.0f}, 1.0e-6f);
    ExpectVectorNear(Mathematics::Vector3::Cross(axes.East, axes.Up), axes.North, 1.0e-6f);
    EXPECT_NEAR(axes.HeightMeters, 25.0f, 1.0e-3f);

    // Near the top pole the frame is the flat world's, shrunk: North points toward the pole.
    const Mathematics::WorldPosition nearPole{kCenter.X, kCenter.Y + kRadius, kCenter.Z - 60.0};
    const Wind::WindLocalAxes top = planet.AxesAt(nearPole);
    EXPECT_GT(top.East.x, 0.0f);
    EXPECT_GT(top.North.z, 0.0f);
    EXPECT_LT(top.East.Length(), 0.02f);
}

TEST(WindFrame, AtAPoleAndAtTheCenterThereIsNoWindDirection)
{
    const Wind::WindFrame planet = Wind::WindFrame::Planet(kCenter, kRadius);
    for (const Mathematics::WorldPosition& point :
         {Mathematics::WorldPosition{kCenter.X, kCenter.Y + kRadius, kCenter.Z},
          Mathematics::WorldPosition{kCenter.X, kCenter.Y - kRadius, kCenter.Z}, kCenter})
    {
        const Wind::WindLocalAxes axes = planet.AxesAt(point);
        EXPECT_EQ(axes.East.Length(), 0.0f);
        EXPECT_EQ(axes.North.Length(), 0.0f);
    }
}
