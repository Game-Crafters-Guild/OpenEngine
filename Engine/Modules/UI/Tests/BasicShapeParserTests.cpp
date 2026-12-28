// The CSS basic shapes that `shape-part` takes: polygon(), circle(), ellipse() and inset(), in px
// and percentages of the border box, and the text the parser refuses.

#include <gtest/gtest.h>

#include "../Source/Parsers/CSSParserDetail.h"

using namespace GameEngine;
using namespace GameEngine::UIParsing::CSSDetail;

TEST(BasicShapeParser, APolygonKeepsItsPointsInOrderInPxAndPercent)
{
    const std::optional<BasicShape> shape = ParseBasicShape("polygon(0 0, 100% 0, 12px 100%)");
    ASSERT_TRUE(shape);
    EXPECT_EQ(shape->Kind, BasicShapeKind::Polygon);
    ASSERT_EQ(shape->Points.size(), 3u);
    EXPECT_EQ(shape->Points[0].X, StyleLength::Px(0.0f));
    EXPECT_EQ(shape->Points[1].X, StyleLength::Percent(100.0f));
    EXPECT_EQ(shape->Points[2].X, StyleLength::Px(12.0f));
    EXPECT_EQ(shape->Points[2].Y, StyleLength::Percent(100.0f));
}

TEST(BasicShapeParser, APolygonTakesPointsOutsideItsBoxAndAFillRule)
{
    const std::optional<BasicShape> shape = ParseBasicShape("POLYGON(evenodd, 50% 50%, -12% -58%, 112% -58%)");
    ASSERT_TRUE(shape);
    ASSERT_EQ(shape->Points.size(), 3u);
    EXPECT_EQ(shape->Points[1].X, StyleLength::Percent(-12.0f));
    EXPECT_EQ(shape->Points[2].Y, StyleLength::Percent(-58.0f));
}

TEST(BasicShapeParser, APolygonKeepsMorePointsThanAPartTakesForThePainterToReport)
{
    const std::optional<BasicShape> shape =
        ParseBasicShape("polygon(0 0, 1px 0, 2px 0, 3px 0, 4px 1px, 4px 2px, 3px 3px, 2px 3px, 1px 3px, 0 2px)");
    ASSERT_TRUE(shape);
    EXPECT_EQ(shape->Points.size(), 10u);
}

TEST(BasicShapeParser, ACircleTakesARadiusAndAPosition)
{
    const std::optional<BasicShape> shape = ParseBasicShape("circle(16px at left 25%)");
    ASSERT_TRUE(shape);
    EXPECT_EQ(shape->Kind, BasicShapeKind::Circle);
    EXPECT_EQ(shape->RadiusX.Kind, BasicShapeRadius::Keyword::Length);
    EXPECT_EQ(shape->RadiusX.Length, StyleLength::Px(16.0f));
    EXPECT_EQ(shape->Center.X, StyleLength::Percent(0.0f));
    EXPECT_EQ(shape->Center.Y, StyleLength::Percent(25.0f));
}

TEST(BasicShapeParser, ACircleWithNoArgumentsIsTheClosestSideAtTheCenter)
{
    const std::optional<BasicShape> shape = ParseBasicShape("circle()");
    ASSERT_TRUE(shape);
    EXPECT_EQ(shape->RadiusX.Kind, BasicShapeRadius::Keyword::ClosestSide);
    EXPECT_EQ(shape->Center.X, StyleLength::Percent(50.0f));
    EXPECT_EQ(shape->Center.Y, StyleLength::Percent(50.0f));
}

TEST(BasicShapeParser, AnEllipseTakesTwoRadiiAndAVerticalKeywordFirst)
{
    const std::optional<BasicShape> shape = ParseBasicShape("ellipse(farthest-side 40% at top right)");
    ASSERT_TRUE(shape);
    EXPECT_EQ(shape->Kind, BasicShapeKind::Ellipse);
    EXPECT_EQ(shape->RadiusX.Kind, BasicShapeRadius::Keyword::FarthestSide);
    EXPECT_EQ(shape->RadiusY.Length, StyleLength::Percent(40.0f));
    EXPECT_EQ(shape->Center.X, StyleLength::Percent(100.0f));
    EXPECT_EQ(shape->Center.Y, StyleLength::Percent(0.0f));
}

TEST(BasicShapeParser, AnInsetExpandsItsEdgesAndCornersAsTheBoxShorthandsDo)
{
    const std::optional<BasicShape> shape = ParseBasicShape("inset(4px 10% round 6px 2px)");
    ASSERT_TRUE(shape);
    EXPECT_EQ(shape->Kind, BasicShapeKind::Inset);
    EXPECT_EQ(shape->InsetTop, StyleLength::Px(4.0f));
    EXPECT_EQ(shape->InsetRight, StyleLength::Percent(10.0f));
    EXPECT_EQ(shape->InsetBottom, StyleLength::Px(4.0f));
    EXPECT_EQ(shape->InsetLeft, StyleLength::Percent(10.0f));
    EXPECT_EQ(shape->InsetRadii[0].Horizontal, StyleLength::Px(6.0f));
    EXPECT_EQ(shape->InsetRadii[1].Vertical, StyleLength::Px(2.0f));
    EXPECT_EQ(shape->InsetRadii[2].Horizontal, StyleLength::Px(6.0f));
}

TEST(BasicShapeParser, RefusesWhatIsNotABasicShape)
{
    EXPECT_FALSE(ParseBasicShape("polygon(0 0, 10px 0)")) << "a polygon has at least three points";
    EXPECT_FALSE(ParseBasicShape("polygon(0 0, 10px 0, 5px)")) << "a point has two coordinates";
    EXPECT_FALSE(ParseBasicShape("polygon(0 0 10px 0 5px 5px)")) << "commas separate the points";
    EXPECT_FALSE(ParseBasicShape("circle(-4px)")) << "a radius is not negative";
    EXPECT_FALSE(ParseBasicShape("ellipse(4px)")) << "an ellipse has two radii";
    EXPECT_FALSE(ParseBasicShape("inset(1px 2px 3px 4px 5px)"));
    EXPECT_FALSE(ParseBasicShape("circle(4em)")) << "only px and % lengths";
    EXPECT_FALSE(ParseBasicShape("path('M0 0')"));
    EXPECT_FALSE(ParseBasicShape("polygon(calc(1px) 0, 1px 1px, 0 1px)"));
    EXPECT_FALSE(ParseBasicShape("square(4px)"));
}
