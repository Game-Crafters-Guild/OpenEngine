#include "HexGridHelpers.h"

#include <gtest/gtest.h>

#include <limits>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

TEST(HexGridHelpersTest, GetNeighborOffsetsEvenRowValues)
{
    int32 dx[6], dz[6];
    uint32 count = 0;

    HexGrid::GetNeighborOffsets(0, dx, dz, count);

    EXPECT_EQ(count, 6u);
    // Even row offsets (odd-r offset hex grid)
    EXPECT_EQ(dx[0],  1); EXPECT_EQ(dz[0],  0);
    EXPECT_EQ(dx[1],  0); EXPECT_EQ(dz[1], -1);
    EXPECT_EQ(dx[2], -1); EXPECT_EQ(dz[2], -1);
    EXPECT_EQ(dx[3], -1); EXPECT_EQ(dz[3],  0);
    EXPECT_EQ(dx[4], -1); EXPECT_EQ(dz[4],  1);
    EXPECT_EQ(dx[5],  0); EXPECT_EQ(dz[5],  1);
}

TEST(HexGridHelpersTest, GetNeighborOffsetsOddRowValues)
{
    int32 dx[6], dz[6];
    uint32 count = 0;

    HexGrid::GetNeighborOffsets(1, dx, dz, count);

    EXPECT_EQ(count, 6u);
    // Odd row offsets (odd-r offset hex grid)
    EXPECT_EQ(dx[0],  1); EXPECT_EQ(dz[0],  0);
    EXPECT_EQ(dx[1],  1); EXPECT_EQ(dz[1], -1);
    EXPECT_EQ(dx[2],  0); EXPECT_EQ(dz[2], -1);
    EXPECT_EQ(dx[3], -1); EXPECT_EQ(dz[3],  0);
    EXPECT_EQ(dx[4],  0); EXPECT_EQ(dz[4],  1);
    EXPECT_EQ(dx[5],  1); EXPECT_EQ(dz[5],  1);
}

TEST(HexGridHelpersTest, DistanceReturnsZeroForSameCell)
{
    float32 dist = HexGrid::Distance(3, 3, 3, 3);
    EXPECT_FLOAT_EQ(dist, 0.0f);
}

TEST(HexGridHelpersTest, DistanceReturnsOneForAdjacentCells)
{
    float32 dist = HexGrid::Distance(3, 0, 4, 0);
    EXPECT_FLOAT_EQ(dist, 1.0f);

    float32 dist2 = HexGrid::Distance(3, 0, 2, 1);
    EXPECT_FLOAT_EQ(dist2, 1.0f);
}

TEST(HexGridHelpersTest, LocalToHexAndHexToLocalRoundTrip)
{
    const float32 cellSize = 1.0f;

    float32 localX = 0.0f, localZ = 0.0f;
    HexGrid::HexToLocal(3, 2, cellSize, localX, localZ);

    int32 col = 0, row = 0;
    ASSERT_TRUE(HexGrid::LocalToHex(localX, localZ, cellSize, col, row));

    EXPECT_EQ(col, 3);
    EXPECT_EQ(row, 2);
}

TEST(HexGridHelpersTest, LocalToHexAndHexToLocalRoundTripOddRow)
{
    const float32 cellSize = 1.0f;

    float32 localX = 0.0f, localZ = 0.0f;
    HexGrid::HexToLocal(4, 3, cellSize, localX, localZ);

    int32 col = 0, row = 0;
    ASSERT_TRUE(HexGrid::LocalToHex(localX, localZ, cellSize, col, row));

    EXPECT_EQ(col, 4);
    EXPECT_EQ(row, 3);
}

// NaN, both infinities and finite values past the int32 range, on X and on Z: LocalToHex writes no
// coordinate.
TEST(HexGridHelpersTest, LocalToHexRefusesCoordinatesItCannotConvert)
{
    const float32 unconvertible[] = {std::numeric_limits<float32>::quiet_NaN(), std::numeric_limits<float32>::infinity(),
                                     -std::numeric_limits<float32>::infinity(), 1.0e30f, -1.0e30f};
    for (const float32 bad : unconvertible)
    {
        for (const bool onX : {true, false})
        {
            int32 col = 77, row = 88;
            EXPECT_FALSE(HexGrid::LocalToHex(onX ? bad : 2.5f, onX ? 2.5f : bad, 1.0f, col, row))
                << (onX ? "x = " : "z = ") << bad;
            EXPECT_EQ(col, 77) << (onX ? "x = " : "z = ") << bad;
            EXPECT_EQ(row, 88) << (onX ? "x = " : "z = ") << bad;
        }
    }
}

TEST(HexGridHelpersTest, DistanceIsSymmetric)
{
    float32 distAB = HexGrid::Distance(1, 2, 5, 7);
    float32 distBA = HexGrid::Distance(5, 7, 1, 2);

    EXPECT_FLOAT_EQ(distAB, distBA);
}

TEST(HexGridHelpersTest, DistanceMultiStep)
{
    // Two steps away in hex grid
    float32 dist = HexGrid::Distance(0, 0, 2, 0);
    EXPECT_FLOAT_EQ(dist, 2.0f);

    // Farther away
    float32 dist2 = HexGrid::Distance(0, 0, 3, 3);
    EXPECT_GT(dist2, 2.0f);
}
