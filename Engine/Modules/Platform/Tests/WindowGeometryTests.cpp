// The value of the --window launch flag of the editor and the Player: <width>x<height>[+<x>+<y>].

#include "Platform/WindowGeometry.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>

using GameEngine::Mathematics::RectInt;
using GameEngine::Platform::ParseWindowGeometry;
using GameEngine::Platform::WindowGeometry;

TEST(WindowGeometry, SizeAndPositionWithANegativeCoordinate)
{
    const std::optional<WindowGeometry> geometry = ParseWindowGeometry("1920x1080+40+-60");
    ASSERT_TRUE(geometry);
    EXPECT_EQ(geometry->Rect, (RectInt{40, -60, 1920, 1080}));
    EXPECT_TRUE(geometry->HasPosition);
}

TEST(WindowGeometry, SizeOnlyLeavesThePlaceToTheSystem)
{
    const std::optional<WindowGeometry> geometry = ParseWindowGeometry("1280x720");
    ASSERT_TRUE(geometry);
    EXPECT_EQ(geometry->Rect, (RectInt{0, 0, 1280, 720}));
    EXPECT_FALSE(geometry->HasPosition);
}

// A malformed value is refused, not read in part: a window that a script places must not open elsewhere.
TEST(WindowGeometry, MalformedValuesAreRefused)
{
    for (const char* value : {"", "1920x1080+40", "1920x1080+40,40", "0x1080", "1920x-1", "1920*1080",
                              "1920x1080+40+40+1", "1920x1080+x+0", "99999999999x1080"})
        EXPECT_FALSE(ParseWindowGeometry(value)) << value;
}

TEST(WindowGeometry, TheRefusalNamesTheValueAndTheForm)
{
    const std::string refusal = GameEngine::Platform::WindowGeometryRefusal("1920x1080+40");
    EXPECT_NE(refusal.find("'1920x1080+40'"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("--window <width>x<height>[+<x>+<y>]"), std::string::npos) << refusal;
}
