#include "Mathematics/Rect.h"

#include <gtest/gtest.h>

#include <limits>

using GameEngine::Mathematics::Rect;
using GameEngine::Mathematics::RectInt;

TEST(RectTests, IntersectionIsTheAreaBothRectsCover)
{
    const Rect a{10.0f, 20.0f, 30.0f, 40.0f};
    const Rect b{25.0f, 5.0f, 100.0f, 30.0f};
    EXPECT_EQ(a.Intersection(b), (Rect{25.0f, 20.0f, 15.0f, 15.0f}));
    EXPECT_EQ(b.Intersection(a), a.Intersection(b));
    EXPECT_EQ(a.Intersection(a), a);
}

TEST(RectTests, IntersectionOfApartOrTouchingRectsIsEmpty)
{
    const Rect a{0.0f, 0.0f, 10.0f, 10.0f};
    EXPECT_TRUE(a.Intersection(Rect{20.0f, 0.0f, 5.0f, 5.0f}).IsEmpty());
    EXPECT_TRUE(a.Intersection(Rect{10.0f, 0.0f, 5.0f, 5.0f}).IsEmpty());
    EXPECT_FALSE(a.Intersection(Rect{9.5f, 9.5f, 5.0f, 5.0f}).IsEmpty());
}

TEST(RectTests, IsEmptyWhenAWidthOrHeightIsNotPositive)
{
    EXPECT_TRUE(Rect{}.IsEmpty());
    EXPECT_TRUE((Rect{0.0f, 0.0f, 5.0f, 0.0f}).IsEmpty());
    EXPECT_TRUE((Rect{0.0f, 0.0f, -1.0f, 5.0f}).IsEmpty());
    EXPECT_TRUE((Rect{0.0f, 0.0f, std::numeric_limits<float>::quiet_NaN(), 5.0f}).IsEmpty());
    EXPECT_FALSE((Rect{0.0f, 0.0f, 0.5f, 0.5f}).IsEmpty());
}

TEST(RectTests, UnionOfOverlappingRectsIsTheSmallestRectHoldingBoth)
{
    const Rect a{10.0f, 20.0f, 30.0f, 40.0f};
    const Rect b{25.0f, 5.0f, 100.0f, 30.0f};
    const Rect united = a.Union(b);
    EXPECT_EQ(united, Rect::FromEdges(10.0f, 5.0f, 125.0f, 60.0f));
    EXPECT_EQ(b.Union(a), united);
    EXPECT_EQ(united.Intersection(a), a);
    EXPECT_EQ(united.Intersection(b), b);
    EXPECT_EQ(a.Union(a), a);
}

TEST(RectTests, UnionOfApartRectsSpansTheGapBetweenThem)
{
    const Rect a{0.0f, 0.0f, 10.0f, 10.0f};
    const Rect b{20.0f, 30.0f, 5.0f, 5.0f};
    EXPECT_EQ(a.Union(b), (Rect{0.0f, 0.0f, 25.0f, 35.0f}));
    EXPECT_EQ(b.Union(a), a.Union(b));
}

TEST(RectTests, UnionWithARectInsideIsTheOuterRect)
{
    const Rect outer{0.0f, 0.0f, 100.0f, 100.0f};
    const Rect inner{10.0f, 10.0f, 5.0f, 5.0f};
    EXPECT_EQ(outer.Union(inner), outer);
    EXPECT_EQ(inner.Union(outer), outer);
}

TEST(RectTests, UnionWithAnEmptyRectIsTheOtherRect)
{
    const Rect a{10.0f, 20.0f, 30.0f, 40.0f};
    const Rect farLine{500.0f, -500.0f, 0.0f, 10.0f};
    const Rect noWidth{-50.0f, -50.0f, std::numeric_limits<float>::quiet_NaN(), 5.0f};
    const Rect noHeight{500.0f, 500.0f, 10.0f, 0.0f};
    EXPECT_EQ(a.Union(Rect{}), a);
    EXPECT_EQ(Rect{}.Union(a), a);
    EXPECT_EQ(a.Union(farLine), a);
    EXPECT_EQ(farLine.Union(a), a);
    EXPECT_EQ(a.Union(noWidth), a);
    EXPECT_EQ(noWidth.Union(a), a);
    EXPECT_EQ(a.Union(noHeight), a);
    EXPECT_EQ(noHeight.Union(a), a);
    EXPECT_TRUE(Rect{}.Union(farLine).IsEmpty());
    EXPECT_TRUE(farLine.Union(noWidth).IsEmpty());

    const Rect b{25.0f, 5.0f, 100.0f, 30.0f};
    const Rect bound = Rect{}.Union(a).Union(farLine).Union(b);
    EXPECT_EQ(bound, a.Union(b));
}

// A rect touches the cells its edges lie in, clamped to the grid: a high edge on a cell border touches the cell
// past it, a zero-area rect touches the cell under it, and an inverted or NaN rect touches none.
TEST(RectTests, UnitGridCellsAreTheCellsEachEdgeLiesIn)
{
    EXPECT_EQ(Rect::FromEdges(0.25f, 0.5f, 0.5f, 0.75f).UnitGridCells(4u), (RectInt{1, 2, 2, 2})) << "edges on borders";
    EXPECT_EQ((Rect{0.0f, 0.0f, 1.0f, 1.0f}).UnitGridCells(4u), (RectInt{0, 0, 4, 4})) << "edges at 0 and 1";
    EXPECT_EQ((Rect{0.6f, 0.1f, 0.0f, 0.0f}).UnitGridCells(4u), (RectInt{2, 0, 1, 1})) << "zero area";
    EXPECT_EQ((Rect{0.5f, 0.3f, 0.0f, 0.4f}).UnitGridCells(4u), (RectInt{2, 1, 1, 2})) << "zero width";
    EXPECT_EQ(Rect::FromEdges(-0.5f, 1.25f, -0.25f, 1.5f).UnitGridCells(4u), (RectInt{0, 3, 1, 1})) << "outside";
    EXPECT_EQ(Rect::FromEdges(-1.0f, -1.0f, 2.0f, 2.0f).UnitGridCells(4u), (RectInt{0, 0, 4, 4})) << "around";
    EXPECT_EQ((Rect{0.5f, 0.5f, -0.25f, 0.25f}).UnitGridCells(4u), RectInt{}) << "inverted";
    const float nan = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ((Rect{0.5f, 0.5f, nan, 0.25f}).UnitGridCells(4u), RectInt{}) << "NaN";
}
