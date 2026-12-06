#include "Pathfinding/PathBuffer.h"

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

namespace
{

Mathematics::WorldPosition MakePathPoint(float32 x, float32 y, float32 z)
{
    return Mathematics::WorldPosition{x, y, z};
}

} // namespace

class PathBufferTest : public ::testing::Test
{
protected:
    PathBuffer m_Buffer;
};

TEST_F(PathBufferTest, AllocatePathReturnsValidHandle)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 0.0f, 2.0f), MakePathPoint(3.0f, 0.0f, 4.0f)};
    PathHandle handle = m_Buffer.AllocatePath(points, 2);

    EXPECT_TRUE(handle.IsValid());
    EXPECT_EQ(m_Buffer.GetPointCount(handle), 2u);
}

TEST_F(PathBufferTest, FreePathInvalidatesHandle)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 0.0f, 2.0f)};
    PathHandle handle = m_Buffer.AllocatePath(points, 1);

    m_Buffer.FreePath(handle);

    EXPECT_EQ(m_Buffer.GetPointCount(handle), 0u);
}

TEST_F(PathBufferTest, GetPointReturnsCorrectData)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 2.0f, 3.0f), MakePathPoint(4.0f, 5.0f, 6.0f)};
    PathHandle handle = m_Buffer.AllocatePath(points, 2);

    Mathematics::WorldPosition p0 = m_Buffer.GetPoint(handle, 0);
    Mathematics::WorldPosition p1 = m_Buffer.GetPoint(handle, 1);

    EXPECT_DOUBLE_EQ(p0.X, 1.0f);
    EXPECT_DOUBLE_EQ(p0.Y, 2.0f);
    EXPECT_DOUBLE_EQ(p0.Z, 3.0f);
    EXPECT_DOUBLE_EQ(p1.X, 4.0f);
    EXPECT_DOUBLE_EQ(p1.Y, 5.0f);
    EXPECT_DOUBLE_EQ(p1.Z, 6.0f);
}

TEST_F(PathBufferTest, GetPointOutOfBoundsReturnsZero)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 2.0f, 3.0f)};
    PathHandle handle = m_Buffer.AllocatePath(points, 1);

    Mathematics::WorldPosition p = m_Buffer.GetPoint(handle, 99);

    EXPECT_DOUBLE_EQ(p.X, 0.0f);
    EXPECT_DOUBLE_EQ(p.Y, 0.0f);
    EXPECT_DOUBLE_EQ(p.Z, 0.0f);
}

TEST_F(PathBufferTest, CopyPointsCopiesCorrectly)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 0.0f, 0.0f), MakePathPoint(2.0f, 0.0f, 0.0f), MakePathPoint(3.0f, 0.0f, 0.0f)};
    PathHandle handle = m_Buffer.AllocatePath(points, 3);

    Mathematics::WorldPosition outBuffer[3] = {};
    uint32 copied = m_Buffer.CopyPoints(handle, outBuffer, 3);

    EXPECT_EQ(copied, 3u);
    EXPECT_DOUBLE_EQ(outBuffer[0].X, 1.0f);
    EXPECT_DOUBLE_EQ(outBuffer[1].X, 2.0f);
    EXPECT_DOUBLE_EQ(outBuffer[2].X, 3.0f);
}

TEST_F(PathBufferTest, CopyPointsWithSmallerBufferTruncates)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 0.0f, 0.0f), MakePathPoint(2.0f, 0.0f, 0.0f), MakePathPoint(3.0f, 0.0f, 0.0f)};
    PathHandle handle = m_Buffer.AllocatePath(points, 3);

    Mathematics::WorldPosition outBuffer[2] = {};
    uint32 copied = m_Buffer.CopyPoints(handle, outBuffer, 2);

    EXPECT_EQ(copied, 2u);
    EXPECT_DOUBLE_EQ(outBuffer[0].X, 1.0f);
    EXPECT_DOUBLE_EQ(outBuffer[1].X, 2.0f);
}

TEST_F(PathBufferTest, MultipleAllocationsAndFreeListReuse)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 0.0f, 0.0f)};

    PathHandle h1 = m_Buffer.AllocatePath(points, 1);
    PathHandle h2 = m_Buffer.AllocatePath(points, 1);

    m_Buffer.FreePath(h1);

    Mathematics::WorldPosition newPoints[] = {MakePathPoint(9.0f, 0.0f, 0.0f)};
    PathHandle h3 = m_Buffer.AllocatePath(newPoints, 1);

    EXPECT_EQ(h3.Index, h1.Index);
    EXPECT_NE(h3.Generation, h1.Generation);

    EXPECT_EQ(m_Buffer.GetPointCount(h2), 1u);

    Mathematics::WorldPosition p = m_Buffer.GetPoint(h3, 0);
    EXPECT_DOUBLE_EQ(p.X, 9.0f);
}

TEST_F(PathBufferTest, GenerationPreventsUseAfterFree)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 0.0f, 0.0f)};
    PathHandle h1 = m_Buffer.AllocatePath(points, 1);

    m_Buffer.FreePath(h1);

    Mathematics::WorldPosition newPoints[] = {MakePathPoint(5.0f, 0.0f, 0.0f)};
    PathHandle h2 = m_Buffer.AllocatePath(newPoints, 1);

    EXPECT_EQ(h2.Index, h1.Index);

    EXPECT_EQ(m_Buffer.GetPointCount(h1), 0u);
    Mathematics::WorldPosition stale = m_Buffer.GetPoint(h1, 0);
    EXPECT_DOUBLE_EQ(stale.X, 0.0f);

    EXPECT_EQ(m_Buffer.GetPointCount(h2), 1u);
    Mathematics::WorldPosition fresh = m_Buffer.GetPoint(h2, 0);
    EXPECT_DOUBLE_EQ(fresh.X, 5.0f);
}

TEST_F(PathBufferTest, ClearRemovesAllEntries)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 0.0f, 0.0f)};
    PathHandle h1 = m_Buffer.AllocatePath(points, 1);
    PathHandle h2 = m_Buffer.AllocatePath(points, 1);

    m_Buffer.Clear();

    EXPECT_EQ(m_Buffer.GetPointCount(h1), 0u);
    EXPECT_EQ(m_Buffer.GetPointCount(h2), 0u);
}

TEST_F(PathBufferTest, CopyPointsZeroCapacityReturnsZero)
{
    Mathematics::WorldPosition points[] = {MakePathPoint(1.0f, 2.0f, 3.0f)};
    PathHandle h = m_Buffer.AllocatePath(points, 1);

    uint32 copied = m_Buffer.CopyPoints(h, nullptr, 0);
    EXPECT_EQ(copied, 0u);
}

TEST_F(PathBufferTest, CopyPointsInvalidHandleReturnsZero)
{
    PathHandle invalid{999, 999};
    Mathematics::WorldPosition outBuffer[4];
    uint32 copied = m_Buffer.CopyPoints(invalid, outBuffer, 4);
    EXPECT_EQ(copied, 0u);
}
