#include "MarkerScanner.h"

#include <gtest/gtest.h>

using namespace GameEngine::ComponentScanner;

namespace
{

std::vector<std::string> Lines(const std::string& s)
{
    std::vector<std::string> lines;
    std::string current;
    for (char c : s)
    {
        if (c == '\n')
        {
            lines.push_back(current);
            current.clear();
        }
        else
        {
            current.push_back(c);
        }
    }
    lines.push_back(current);
    return lines;
}

MarkerLines Scan(const std::string& text)
{
    std::vector<SourceWarning> warnings;
    return MarkerScanner::Scan(Lines(text), warnings);
}

} // namespace

TEST(MarkerScanner, DetectsEachMarkerInLineComments)
{
    const MarkerLines m = Scan("a // @ge-no-add\nb // @ge-readonly\nc // @ge-hidden\nd");
    EXPECT_TRUE(m.NoAdd.Contains(1));
    EXPECT_TRUE(m.ReadOnly.Contains(2));
    EXPECT_TRUE(m.Hidden.Contains(3));
    EXPECT_FALSE(m.NoAdd.Contains(4));
}

TEST(MarkerScanner, DetectsEditorOnlyMarkerOnlyInALineComment)
{
    const MarkerLines m = Scan("// @ge-editor-only  stripped from exports\nstruct Measure {};\nconst char* s = \"@ge-editor-only\";");
    EXPECT_TRUE(m.EditorOnly.Contains(1));
    EXPECT_FALSE(m.EditorOnly.Contains(3));
    EXPECT_TRUE(m.NoAdd.Empty());
}

// The text after a struct's @ge-readonly or @ge-engine-internal names the system that writes it; @ge-tag
// marks a component with no fields.
TEST(MarkerScanner, ReadsTheWriterAfterAStructMarkerAndTheTag)
{
    const MarkerLines m = Scan("// @ge-readonly TransformHierarchySystem\n// @ge-engine-internal: render extraction\n"
                               "// @ge-tag\n// @ge-readonly");
    ASSERT_TRUE(m.Writers.Contains(1));
    ASSERT_TRUE(m.Writers.Contains(2));
    ASSERT_TRUE(m.Writers.Contains(4));
    EXPECT_EQ("TransformHierarchySystem", *m.Writers.Find(1));
    EXPECT_EQ("render extraction", *m.Writers.Find(2));
    EXPECT_TRUE(m.Tag.Contains(3));
    EXPECT_EQ("", *m.Writers.Find(4));
}

TEST(MarkerScanner, DetectsMarkerInTrailingComment)
{
    const MarkerLines m = Scan("float Radius = 1.0f;  // @ge-readonly runtime handle");
    EXPECT_TRUE(m.ReadOnly.Contains(1));
}

TEST(MarkerScanner, IgnoresMarkerTextOutsideALineComment)
{
    // No "//" on the line -> not a marker (the token appears in code or a string).
    const MarkerLines m = Scan("const char* s = \"@ge-hidden\";\nint x; @ge-readonly");
    EXPECT_TRUE(m.Hidden.Empty());
    EXPECT_TRUE(m.ReadOnly.Empty());
}

TEST(MarkerScanner, RecordsMultipleDistinctMarkersOnOneLine)
{
    const MarkerLines m = Scan("int x;  // @ge-readonly @ge-hidden\nuint32 Handle = 0; // [DoNotSerialize] @ge-readonly GraphStore handle");
    EXPECT_TRUE(m.ReadOnly.Contains(1));
    EXPECT_TRUE(m.Hidden.Contains(1));
    EXPECT_TRUE(m.DoNotSerialize.Contains(2));
    EXPECT_TRUE(m.ReadOnly.Contains(2));
    ASSERT_TRUE(m.Writers.Contains(2));
    EXPECT_EQ("GraphStore handle", *m.Writers.Find(2));
}

// A comment that starts with prose carries no marker and gives no warning, though it names one.
TEST(MarkerScanner, IgnoresAMarkerNamedInProse)
{
    std::vector<SourceWarning> warnings;
    const MarkerLines m = MarkerScanner::Scan(
        Lines("// bound, and each field's @ge-range states the same numbers. A direction wraps into [0, 360).\n"
              "// for a struct marked // @ge-no-add and for a struct another component's field holds.\n"
              "EngineOwned, // \"// @ge-readonly\" on the struct: the engine writes it\n"
              "int Handle; // runtime state [DoNotSerialize] in prose\n"
              "float Gain; // the slider takes @ge-range 0 1"),
        warnings);
    EXPECT_TRUE(m.Ranges.Empty());
    EXPECT_TRUE(m.NoAdd.Empty());
    EXPECT_TRUE(m.ReadOnly.Empty());
    EXPECT_TRUE(m.DoNotSerialize.Empty());
    EXPECT_TRUE(warnings.empty());
}

// The comment starts at the first "//" outside a literal, so a "//" in a default value hides no marker.
TEST(MarkerScanner, RecordsAMarkerAfterALiteralThatHoldsSlashes)
{
    const MarkerLines m = Scan("char Url[64] = \"https://example.com\"; // @ge-tooltip Site\n"
                               "char Slash = '/'; uint32 Mask = 0xFF'FF'FF'FF; // @ge-hidden\n"
                               "int Gap = 0; /* a // b */ // @ge-hidden\n"
                               "const char* Path = R\"x(a\"//b)x\"; // @ge-hidden");
    ASSERT_TRUE(m.Tooltips.Contains(1));
    EXPECT_EQ("Site", *m.Tooltips.Find(1));
    EXPECT_TRUE(m.Hidden.Contains(2));
    EXPECT_TRUE(m.Hidden.Contains(3));
    EXPECT_TRUE(m.Hidden.Contains(4));
}

// A documentation comment is not a marker comment: its marker is not recorded, and the warning states the fix.
TEST(MarkerScanner, WarnsOnAMarkerInADocumentationComment)
{
    for (const char* line :
         {"/// @ge-hidden", "int Member = 0; ///< @ge-hidden", "//! @ge-hidden", "int Other = 0; //!< @ge-hidden"})
    {
        std::vector<SourceWarning> warnings;
        const MarkerLines m = MarkerScanner::Scan(Lines(line), warnings);
        EXPECT_TRUE(m.Hidden.Empty()) << line;
        ASSERT_EQ(1u, warnings.size()) << line;
        EXPECT_EQ(1, warnings[0].Line) << line;
        EXPECT_NE(std::string::npos, warnings[0].Message.find("write the marker on its own // line")) << line;
    }
}

TEST(MarkerScanner, CapturesRangeBounds)
{
    struct Case
    {
        const char* Line;
        double Min;
        std::optional<double> Max;
    };
    const Case cases[] = {
        {"float Interval;  // @ge-range 0", 0.0, std::nullopt},
        {"float Interval;  // @ge-range 0 seconds, open maximum", 0.0, std::nullopt},
        {"float Interval;  // @ge-range: 0 60", 0.0, 60.0},
        {"float Bias = 0.5f;  // @ge-range -1.5 1.5 signed", -1.5, 1.5},
    };
    for (const Case& c : cases)
    {
        const MarkerLines m = Scan(c.Line);
        ASSERT_TRUE(m.Ranges.Contains(1)) << c.Line;
        EXPECT_EQ(c.Min, m.Ranges.Find(1)->Min) << c.Line;
        EXPECT_EQ(c.Max, m.Ranges.Find(1)->Max) << c.Line;
    }
}

TEST(MarkerScanner, RejectsMalformedRange)
{
    for (const char* line : {"float Interval;  // @ge-range", "float Interval;  // @ge-range abc",
                             "float Interval;  // @ge-range 1 0", "float Interval;  // @ge-range NaN 1"})
    {
        std::vector<SourceWarning> warnings;
        const MarkerLines m = MarkerScanner::Scan(Lines(line), warnings);
        EXPECT_TRUE(m.Ranges.Empty()) << line;
        ASSERT_EQ(1u, warnings.size()) << line;
        EXPECT_EQ(1, warnings[0].Line) << line;
        EXPECT_NE(std::string::npos, warnings[0].Message.find("malformed @ge-range marker")) << line;
    }
}

TEST(MarkerScanner, CapturesTooltipText)
{
    struct Case
    {
        const char* Line;
        const char* Expected;
    };
    const Case cases[] = {
        {"float Strength;  // @ge-tooltip Strength of the reflection.", "Strength of the reflection."},
        {"float Strength;  // @ge-tooltip: Strength of the reflection.", "Strength of the reflection."},
        {"float Strength;  // @ge-tooltip = Strength of the reflection.", "Strength of the reflection."},
        {"float Strength;  // @ge-tooltip \"Strength of the \\\"reflection\\\".\"", "Strength of the \"reflection\"."},
    };
    for (const Case& c : cases)
    {
        const MarkerLines m = Scan(c.Line);
        ASSERT_TRUE(m.Tooltips.Contains(1)) << c.Line;
        EXPECT_EQ(c.Expected, *m.Tooltips.Find(1)) << c.Line;
    }
}

TEST(MarkerScanner, DetectsDoNotSerializeMarkerAndAliases)
{
    for (const char* line : {"// [DoNotSerialize]", "// [NonSerializable]", "// [DontSerialize]", "// @DoNotSerialize",
                             "// @NonSerializable", "struct Foo {  // [DoNotSerialize] runtime GPU handle"})
        EXPECT_TRUE(Scan(line).DoNotSerialize.Contains(1)) << line;
}

TEST(MarkerScanner, DoNotSerializeIsCaseInsensitive)
{
    for (const char* line : {"// [donotserialize]", "// [DONOTSERIALIZE]", "// [DoNotSerialize]"})
        EXPECT_TRUE(Scan(line).DoNotSerialize.Contains(1)) << line;
}

TEST(MarkerScanner, DoNotSerializeIgnoredOutsideALineComment)
{
    // The token in code or a string literal (no "//") is not a marker.
    const MarkerLines m = Scan("const char* s = \"[DoNotSerialize]\";\nint DoNotSerialize;");
    EXPECT_TRUE(m.DoNotSerialize.Empty());
}

// A vertical tab and a form feed are C++ white space: between "//" and a marker, and around its text, they go.
TEST(MarkerScanner, ReadsAMarkerBetweenVerticalTabsAndFormFeeds)
{
    const MarkerLines m = Scan("float X; //\v@ge-tooltip\fThe gain\v\n"
                               "// \f@ge-readonly\vTransformHierarchySystem\f\nstruct S {};");
    ASSERT_TRUE(m.Tooltips.Contains(1));
    EXPECT_EQ("The gain", *m.Tooltips.Find(1));
    ASSERT_TRUE(m.Writers.Contains(2));
    EXPECT_EQ("TransformHierarchySystem", *m.Writers.Find(2));
}

// A word is a marker only as a whole, and the text of a tooltip is text up to the end of its line.
TEST(MarkerScanner, WarnsAboutAnUnknownWordAndGivesItNoEffect)
{
    std::vector<SourceWarning> warnings;
    const MarkerLines m = MarkerScanner::Scan(Lines("a // @ge-tags\nb // @ge-hidden @ge-Hidden\nc // @ge-tooltip \"see @ge-hiden\"\n"
                                                    "d // @ge-script @ge-any-thread\ne // about @ge-hiden"),
                                              warnings);
    EXPECT_TRUE(m.Tag.Empty());
    EXPECT_TRUE(m.Hidden.Contains(2));
    ASSERT_EQ(2u, warnings.size());
    EXPECT_EQ(1, warnings[0].Line);
    EXPECT_EQ("unknown marker '@ge-tags' has no effect. Fix: write '@ge-tag', or delete the word.", warnings[0].Message);
    EXPECT_EQ(2, warnings[1].Line);
    EXPECT_EQ("unknown marker '@ge-Hidden' has no effect. Fix: write '@ge-hidden', or delete the word.", warnings[1].Message);
}
