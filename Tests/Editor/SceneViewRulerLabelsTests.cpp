#include "UI/Controls/Widgets/SceneView/SceneViewRulerLabels.h"

#include <gtest/gtest.h>

#include <optional>

using GameEngine::MagnificationLabel;

// The corner readout writes the number and its unit with a space, as the measure overlay writes " px".
TEST(SceneViewRulerLabels, TheMagnificationReadoutSpacesTheUnit)
{
    EXPECT_EQ(MagnificationLabel(1.0f / 9.41f, std::nullopt), "9.41 px");
    EXPECT_EQ(MagnificationLabel(1.0f / 12.5f, std::nullopt), "12.5 px");
    EXPECT_EQ(MagnificationLabel(1.0f / 250.0f, std::nullopt), "250 px");
}

// The readout keeps its decimals, so its text keeps its width while the count of its whole digits does not change.
TEST(SceneViewRulerLabels, TheMagnificationReadoutKeepsItsDecimals)
{
    EXPECT_EQ(MagnificationLabel(1.0f, std::nullopt), "1.00 px");
    EXPECT_EQ(MagnificationLabel(4.0f, std::nullopt), "0.25 px");
    EXPECT_EQ(MagnificationLabel(1.0f / 13.0f, std::nullopt), "13.0 px");
    EXPECT_EQ(MagnificationLabel(1.0f / 9.994f, std::nullopt), "9.99 px");
    EXPECT_EQ(MagnificationLabel(1.0f / 9.996f, std::nullopt), "10.0 px");
    EXPECT_EQ(MagnificationLabel(1.0f / 99.94f, std::nullopt), "99.9 px");
    EXPECT_EQ(MagnificationLabel(1.0f / 99.96f, std::nullopt), "100 px");
}

// The pixel-perfect scale is a multiplier and keeps its form.
TEST(SceneViewRulerLabels, ThePixelPerfectReadoutIsAMultiplier)
{
    EXPECT_EQ(MagnificationLabel(1.0f / 9.41f, 2), "2x");
}
