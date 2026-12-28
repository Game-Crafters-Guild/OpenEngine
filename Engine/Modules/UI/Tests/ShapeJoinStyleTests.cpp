// `shape-join`, `shape-part` and `shape-group`: every value parses into the resolved style, and a
// value a property does not take is dropped with one line that says what it takes.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "LogCapture.h"
#include "Logger/Logger.h"
#include "UI/BasicShape.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/UIElement.h"

using namespace GameEngine;
using namespace GameEngine::UIParsing;

namespace
{

// The joined-shape style that `css` resolves for #t.
ShapeStyle ShapeFor(const std::string& css)
{
    Stylesheet sheet{};
    EXPECT_TRUE(CSSParser::ParseStylesFromString(css, sheet));
    ElementState state{};
    UIElement el;
    el.SetId("t");
    return GetShapeStyle(CSSParser::ComputeStyleFor(el, sheet, state).Visual.ShapeStyleIndex);
}

size_t CountLinesWith(const std::vector<std::string>& lines, const std::string& text)
{
    size_t count = 0;
    for (const std::string& line : lines)
        count += line.find(text) != std::string::npos ? 1u : 0u;
    return count;
}

} // namespace

TEST(ShapeJoinStyle, TheInitialValuesJoinNothing)
{
    const ShapeStyle shape = ShapeFor("#t { opacity: 1; }");
    EXPECT_EQ(shape.Join, ShapeJoinOperation::None);
    EXPECT_FALSE(shape.Part) << "shape-part starts at auto";
    EXPECT_EQ(shape.Group, ShapeGroupMode::None);
}

TEST(ShapeJoinStyle, ShapeJoinTakesEachOperationAndARoundWidth)
{
    EXPECT_EQ(ShapeFor("#t { shape-join: add; }").Join, ShapeJoinOperation::Add);
    EXPECT_EQ(ShapeFor("#t { shape-join: SUBTRACT; }").Join, ShapeJoinOperation::Subtract);
    EXPECT_EQ(ShapeFor("#t { shape-join: intersect; }").Join, ShapeJoinOperation::Intersect);
    EXPECT_EQ(ShapeFor("#t { shape-join: add; shape-join: none; }").Join, ShapeJoinOperation::None);
    const ShapeStyle round = ShapeFor("#t { shape-join: add round 12px; }");
    EXPECT_EQ(round.Join, ShapeJoinOperation::Add);
    EXPECT_FLOAT_EQ(round.RoundPx, 12.0f);
}

TEST(ShapeJoinStyle, ShapePartTakesAutoAndEachBasicShape)
{
    const ShapeStyle polygon = ShapeFor("#t { shape-part: polygon(0 0, 100% 0, 0 100%); }");
    ASSERT_TRUE(polygon.Part);
    EXPECT_EQ(polygon.Part->Kind, BasicShapeKind::Polygon);
    EXPECT_EQ(polygon.Part->Points.size(), 3u);
    for (const auto& [css, kind] : {std::pair{"#t { shape-part: circle(50%); }", BasicShapeKind::Circle},
                                    std::pair{"#t { shape-part: ellipse(4px 8px); }", BasicShapeKind::Ellipse},
                                    std::pair{"#t { shape-part: inset(2px round 4px); }", BasicShapeKind::Inset}})
    {
        const ShapeStyle shape = ShapeFor(css);
        ASSERT_TRUE(shape.Part) << css;
        EXPECT_EQ(shape.Part->Kind, kind) << css;
    }
    EXPECT_FALSE(ShapeFor("#t { shape-part: circle(); shape-part: auto; }").Part);
}

TEST(ShapeJoinStyle, ShapeGroupTakesNoneBoxAndParts)
{
    EXPECT_EQ(ShapeFor("#t { shape-group: box; }").Group, ShapeGroupMode::Box);
    EXPECT_EQ(ShapeFor("#t { shape-group: parts; }").Group, ShapeGroupMode::Parts);
    EXPECT_EQ(ShapeFor("#t { shape-group: parts; shape-group: none; }").Group, ShapeGroupMode::None);
}

TEST(ShapeJoinStyle, TheThreePropertiesKeepEachOther)
{
    const ShapeStyle shape =
        ShapeFor("#t { shape-part: circle(8px); shape-join: subtract round 2px; shape-group: parts; }");
    EXPECT_EQ(shape.Join, ShapeJoinOperation::Subtract);
    EXPECT_FLOAT_EQ(shape.RoundPx, 2.0f);
    ASSERT_TRUE(shape.Part);
    EXPECT_EQ(shape.Part->Kind, BasicShapeKind::Circle);
    EXPECT_EQ(shape.Group, ShapeGroupMode::Parts);
}

TEST(ShapeJoinStyle, AValueAPropertyDoesNotTakeIsDroppedWithOneLineThatSaysWhatItTakes)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture{&lines, Logger::LogLevel::Warning};
    const ShapeStyle shape = ShapeFor("#t { shape-join: add round 4px; shape-part: circle(8px); shape-group: box; }\n"
                                      "#t { shape-join: merge; shape-part: star(5); shape-group: all; }\n"
                                      "#t { shape-join: add round -2px; }");
    Logger::Log::Flush();
    EXPECT_EQ(shape.Join, ShapeJoinOperation::Add) << "the earlier value stands";
    EXPECT_FLOAT_EQ(shape.RoundPx, 4.0f);
    ASSERT_TRUE(shape.Part);
    EXPECT_EQ(shape.Part->Kind, BasicShapeKind::Circle);
    EXPECT_EQ(shape.Group, ShapeGroupMode::Box);
    EXPECT_EQ(CountLinesWith(lines, "'shape-join: merge' is not a value the property takes"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "'shape-join: add round -2px' is not a value the property takes"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "'shape-part: star(5)' is not a value the property takes"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "Write none, box or parts."), 1u);
}

// A value that reaches a property through var() and that the property does not take is reported
// once, however often the style is computed again.
TEST(ShapeJoinStyle, AValueFromVarThatAPropertyDoesNotTakeIsReportedOnce)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture{&lines, Logger::LogLevel::Warning};
    Stylesheet sheet{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString("#t { --join: fuse-through-var; shape-join: var(--join); }", sheet));
    UIElement el;
    el.SetId("t");
    for (int compute = 0; compute < 3; ++compute)
    {
        ElementState state{};
        CSSParser::ComputeStyleFor(el, sheet, state);
    }
    Logger::Log::Flush();
    EXPECT_EQ(CountLinesWith(lines, "'shape-join: fuse-through-var' is not a value the property takes"), 1u);
}

// An author who fixes a refused value and breaks it again sees the line again: each stylesheet
// parse reports its refused values once.
TEST(ShapeJoinStyle, ARefusedValueFixedAndBrokenAgainIsReportedAgain)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture{&lines, Logger::LogLevel::Warning};
    for (const char* css : {"#t { shape-join: merge; }", "#t { shape-join: add; }", "#t { shape-join: merge; }",
                            "#t { --join: merge; shape-join: var(--join); }", "#t { shape-join: add; }",
                            "#t { --join: merge; shape-join: var(--join); }"})
        ShapeFor(css);
    Logger::Log::Flush();
    EXPECT_EQ(CountLinesWith(lines, "'shape-join: merge' is not a value the property takes"), 4u)
        << "a value broken again after a fix was not reported";
}
