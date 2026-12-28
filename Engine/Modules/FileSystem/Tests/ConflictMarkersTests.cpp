// The markers that version control writes around the sides of a merge conflict.

#include "FileSystem/ConflictMarkers.h"

#include <gtest/gtest.h>

#include <string_view>

using GameEngine::FirstConflictMarkerLine;
using GameEngine::FirstSideOfConflicts;

TEST(ConflictMarkers, TheFirstMarkerIsNamedByItsLine)
{
    EXPECT_EQ(FirstConflictMarkerLine("a\nb\r\n<<<<<<< HEAD\nc\n"), 3u);
    EXPECT_EQ(FirstConflictMarkerLine(">>>>>>> theirs"), 1u);
    EXPECT_EQ(FirstConflictMarkerLine("a << b\n====\n"), 0u);
    EXPECT_EQ(FirstConflictMarkerLine(""), 0u);
}

TEST(ConflictMarkers, TheFirstSideIsTheTextFromBeforeTheMerge)
{
    constexpr std::string_view kTwoConflicts = "a\n<<<<<<< HEAD\nmine\n=======\ntheirs\n>>>>>>> theirs\nb\n"
                                               "<<<<<<< HEAD\r\n||||||| base\r\nold\r\n=======\r\n>>>>>>> theirs\r\nc";
    EXPECT_EQ(FirstSideOfConflicts(kTwoConflicts), "a\nmine\nb\nc");
    EXPECT_EQ(FirstSideOfConflicts("a\nb"), "a\nb");
}

TEST(ConflictMarkers, AConflictWithoutAnEndHasNoFirstSide)
{
    for (const std::string_view text : {"<<<<<<< HEAD\nmine\n=======\ntheirs\n", "a\n=======\ntheirs\n>>>>>>> theirs\n",
                                        "<<<<<<< HEAD\n<<<<<<< HEAD\n=======\n>>>>>>> theirs\n"})
        EXPECT_FALSE(FirstSideOfConflicts(text)) << text;
}
