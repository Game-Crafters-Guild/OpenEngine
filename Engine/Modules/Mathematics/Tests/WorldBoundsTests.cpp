#include "Mathematics/WorldBounds.h"

#include <gtest/gtest.h>

using GameEngine::Mathematics::WorldBounds;
using GameEngine::Mathematics::WorldPosition;

TEST(WorldBoundsTests, FromCornersPutsTheSmallerValueOfEachAxisInMin)
{
    // The corners cross on X and Z; 300 km + 1/1024 m has no 32-bit value.
    const WorldPosition a{300000.0 + 1.0 / 1024.0, -2.0, -40.0};
    const WorldPosition b{300000.0, 3.0, 10.0};
    const WorldBounds box = WorldBounds::FromCorners(a, b);
    EXPECT_EQ(box.Min, (WorldPosition{300000.0, -2.0, -40.0}));
    EXPECT_EQ(box.Max, (WorldPosition{300000.0 + 1.0 / 1024.0, 3.0, 10.0}));
    const WorldBounds swapped = WorldBounds::FromCorners(b, a);
    EXPECT_EQ(swapped.Min, box.Min);
    EXPECT_EQ(swapped.Max, box.Max);
}

TEST(WorldBoundsTests, ExpandMovesOnlyTheFacesThatThePointIsOutside)
{
    WorldBounds box = WorldBounds::FromCorners({0.0, 0.0, 0.0}, {1.0, 1.0, 1.0});
    box.Expand({0.5, 0.5, 0.5});
    EXPECT_EQ(box.Min, (WorldPosition{0.0, 0.0, 0.0}));
    EXPECT_EQ(box.Max, (WorldPosition{1.0, 1.0, 1.0}));
    box.Expand({-1.0e9, 0.5, 2.0 + 1.0 / 1024.0});
    EXPECT_EQ(box.Min, (WorldPosition{-1.0e9, 0.0, 0.0}));
    EXPECT_EQ(box.Max, (WorldPosition{1.0, 1.0, 2.0 + 1.0 / 1024.0}));
}

TEST(WorldBoundsTests, DistanceToIsZeroInsideAndTheStraightLineToTheNearestFaceEdgeOrCornerOutside)
{
    const WorldBounds box = WorldBounds::FromCorners({300000.0, 0.0, -10.0}, {300512.0, 60.0, 10.0});
    EXPECT_EQ(box.DistanceTo({300100.0, 30.0, 0.0}), 0.0) << "inside";
    EXPECT_EQ(box.DistanceTo({300100.0, 360.0, 0.0}), 300.0) << "over a face";
    EXPECT_EQ(box.DistanceTo({300515.0, 30.0, 14.0}), 5.0) << "beside an edge";
    EXPECT_EQ(box.DistanceTo({299998.0, -3.0, -16.0}), 7.0) << "past a corner";
    EXPECT_EQ(box.DistanceTo({300512.0 + 1.0 / 1024.0, 30.0, 0.0}), 1.0 / 1024.0) << "300 km out, under a millimeter";
}
