// The pieces every text selection shares (UI/TextSelection.h, UI/TextCursor.h): the caret the
// pointer resolves to, the part of a line a selection fills, and the caret's extend rule. The
// text controls call them; the controls' own suites cover them in place.

#include "UI/TextCursor.h"
#include "UI/TextSelection.h"

#include <gtest/gtest.h>

#include <vector>

using GameEngine::UI::NearestCaretByte;
using GameEngine::UI::SelectedSpanOnLine;
using GameEngine::UI::TextCursor;

namespace
{

// "ab" then a two-byte character then "c": every byte of the character has its x.
const std::vector<float> kCaretMap = {0.0f, 10.0f, 20.0f, 30.0f, 30.0f, 40.0f};

constexpr float kEmptyLineWidth = 7.0f;

} // namespace

TEST(TextSelectionTests, PointerResolvesToTheNearerBoundaryOfTheGlyphUnderIt)
{
    EXPECT_EQ(NearestCaretByte(kCaretMap, 4.0f), 0u) << "left half of the first glyph";
    EXPECT_EQ(NearestCaretByte(kCaretMap, 6.0f), 1u) << "right half of the first glyph";
    EXPECT_EQ(NearestCaretByte(kCaretMap, 99.0f), 5u) << "past the end";
    EXPECT_EQ(NearestCaretByte({}, 3.0f), 0u);
}

TEST(TextSelectionTests, PointerNeverPlacesTheCaretInsideAMultiByteCharacter)
{
    // Bytes 3 and 4 share x = 30: the boundary before the character wins.
    EXPECT_EQ(NearestCaretByte(kCaretMap, 31.0f), 3u);
}

TEST(TextSelectionTests, SelectionFillsTheCoveredPartOfEachLine)
{
    // The line holds bytes [10, 15) of its text; the map is indexed from byte 10.
    const auto inside = SelectedSpanOnLine(kCaretMap, 10, 15, 11, 13, kEmptyLineWidth);
    ASSERT_TRUE(inside.has_value());
    EXPECT_FLOAT_EQ(inside->Left, 10.0f);
    EXPECT_FLOAT_EQ(inside->Width, 20.0f);

    const auto through = SelectedSpanOnLine(kCaretMap, 10, 15, 2, 40, kEmptyLineWidth);
    ASSERT_TRUE(through.has_value());
    EXPECT_FLOAT_EQ(through->Left, 0.0f);
    EXPECT_FLOAT_EQ(through->Width, 40.0f) << "a line the selection runs through is filled to its end";

    EXPECT_FALSE(SelectedSpanOnLine(kCaretMap, 10, 15, 16, 20, kEmptyLineWidth).has_value()) << "after the line";
    EXPECT_FALSE(SelectedSpanOnLine(kCaretMap, 10, 15, 2, 10, kEmptyLineWidth).has_value())
        << "a selection that ends where the line starts covers nothing of it";
}

TEST(TextSelectionTests, ASelectedLineBreakOrEmptyLineStillShows)
{
    const std::vector<float> emptyLine = {0.0f};
    const auto empty = SelectedSpanOnLine(emptyLine, 20, 20, 5, 30, kEmptyLineWidth);
    ASSERT_TRUE(empty.has_value());
    EXPECT_FLOAT_EQ(empty->Width, kEmptyLineWidth);

    const auto lineEnd = SelectedSpanOnLine(kCaretMap, 10, 15, 15, 30, kEmptyLineWidth);
    ASSERT_TRUE(lineEnd.has_value()) << "a selection that starts at the line's end takes its line break";
    EXPECT_FLOAT_EQ(lineEnd->Left, 40.0f);
    EXPECT_FLOAT_EQ(lineEnd->Width, kEmptyLineWidth);
}

TEST(TextSelectionTests, ACaretExtendsFromWhereTheSelectionStarted)
{
    TextCursor cursor;
    cursor.Caret = 4;
    cursor.MoveTo(9, true);
    EXPECT_EQ(cursor.SelectionStart(), 4);
    EXPECT_EQ(cursor.SelectionEnd(), 9);
    cursor.MoveTo(2, true);
    EXPECT_EQ(cursor.SelectionStart(), 2);
    EXPECT_EQ(cursor.SelectionEnd(), 4) << "the anchor stays where the selection started";
    cursor.MoveTo(6, false);
    EXPECT_FALSE(cursor.HasSelection());
    EXPECT_EQ(cursor.Caret, 6);
}
