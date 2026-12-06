// The 2D ruler readout in the corner of a Scene View pane: laid out from SceneViewport.uxml over the editor tokens and
// SceneViewport.css, each glyph of the readout lies inside the readout's box at every content scale, and the box
// covers the corner where the two bands meet. The box keeps its width across a decade of zoom, so the top ruler, which
// starts at its right edge, does not move while the user zooms.

#include <gtest/gtest.h>

#include "Editor/Settings/SceneViewSettings.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Widgets/SceneView/SceneViewRulerLabels.h"

#include "InspectorLayoutFixture.h"
#include "IsolatedUIFixture.h"

#include <optional>
#include <string>
#include <vector>

namespace
{
using GameEngine::UITesting::IsolatedUIFixture;
using GameEngine::UITesting::PhysicalRect;
using InspectorLayoutTesting::ReadEditorFile;

constexpr float kContentScales[] = {1.0f, 1.25f, 1.5f, 1.75f, 2.0f};
// Glyph quads are snapped to device pixels, so an edge can move by up to half a pixel.
constexpr float kEdgeTolerancePx = 0.5f;
// The tallest pane in physical pixels that the longest readout below covers: an 8K display.
constexpr float kTallestPanePx = 4320.0f;
// One decade of zoom: a unit spans 10 to 99.9 physical px, so each readout has two whole digits.
constexpr float kDecadePixelsPerUnit[] = {10.0f, 11.1f, 12.5f, 13.0f, 47.0f, 50.0f, 88.8f, 99.9f};
// The layout keeps a box at the same width to well within this, in physical pixels.
constexpr float kWidthTolerancePx = 0.01f;

/// The longest readout: whole pixels per unit, at the closest 2D zoom (the least near clip) in the tallest pane.
std::string LongestReadout()
{
    return GameEngine::MagnificationLabel(GameEngine::Editor::SceneViewSettings::kMinNearClip / kTallestPanePx,
                                          std::nullopt);
}

/// Lays out the pane's children at `contentScale` with `readout` in the corner. False when the run has no device.
bool BuildPane(IsolatedUIFixture& fixture, float contentScale, const std::string& readout)
{
    const std::string css = ReadEditorFile("Assets/UI/theme/tokens.css") +
                            ReadEditorFile("Assets/UI/controls/SceneViewport/SceneViewport.css");
    if (!fixture.Load(contentScale, ReadEditorFile("Assets/UI/controls/SceneViewport/SceneViewport.uxml"), css))
        return false;
    if (auto* label = dynamic_cast<GameEngine::Label*>(fixture.Element("SceneViewRulerReadout")))
        label->SetText(readout);
    fixture.Settle();
    return true;
}

bool Inside(const GameEngine::UI::UIPrimitive& glyph, const PhysicalRect& box)
{
    return glyph.X >= box.X - kEdgeTolerancePx && glyph.Y >= box.Y - kEdgeTolerancePx &&
           glyph.X + glyph.W <= box.X + box.W + kEdgeTolerancePx &&
           glyph.Y + glyph.H <= box.Y + box.H + kEdgeTolerancePx;
}

void ExpectReadoutFits(const std::string& readout)
{
    for (const float scale : kContentScales)
    {
        SCOPED_TRACE("content scale " + std::to_string(scale) + ", readout \"" + readout + "\"");
        IsolatedUIFixture fixture;
        if (!BuildPane(fixture, scale, readout))
        {
            if (!fixture.DeviceAvailable())
                GTEST_SKIP() << fixture.Diagnostic();
            FAIL() << fixture.Diagnostic();
        }
        ASSERT_NE(dynamic_cast<GameEngine::Label*>(fixture.Element("SceneViewRulerReadout")), nullptr)
            << "the pane layout has no readout label";
        ASSERT_EQ(fixture.ResolvedFontFamily("SceneViewRulerReadout"), "Roboto");

        const PhysicalRect box = fixture.BorderBox("SceneViewRulerReadout");
        const PhysicalRect topBand = fixture.BorderBox("SceneViewRulerBandTop");
        const PhysicalRect leftBand = fixture.BorderBox("SceneViewRulerBandLeft");
        EXPECT_NEAR(box.Y, topBand.Y, kEdgeTolerancePx) << "the readout is not level with the top band";
        EXPECT_NEAR(box.H, topBand.H, kEdgeTolerancePx) << "the readout is not as high as the top band";
        EXPECT_GE(box.W + kEdgeTolerancePx, leftBand.W) << "the readout does not cover the corner square";

        const std::vector<GameEngine::UI::UIPrimitive> glyphs =
            fixture.Primitives("SceneViewRulerReadout", GameEngine::UI::PrimitiveMode::Slug);
        ASSERT_FALSE(glyphs.empty()) << "the readout drew no glyphs; this test is vacuous";
        for (const GameEngine::UI::UIPrimitive& glyph : glyphs)
            EXPECT_TRUE(Inside(glyph, box)) << "a glyph at x " << glyph.X << " to " << glyph.X + glyph.W << ", y "
                                            << glyph.Y << " to " << glyph.Y + glyph.H << " leaves the readout box x "
                                            << box.X << " to " << box.X + box.W << ", y " << box.Y << " to "
                                            << box.Y + box.H;
    }
}
} // namespace

TEST(SceneViewRulerReadoutLayoutTests, TheLongestReadoutFitsItsBoxAtEveryContentScale)
{
    ASSERT_EQ(LongestReadout(), "4320000 px");
    ExpectReadoutFits(LongestReadout());
}

TEST(SceneViewRulerReadoutLayoutTests, AFractionalReadoutFitsItsBoxAtEveryContentScale)
{
    // Four world units per pixel: a unit spans 0.25 px.
    const std::string readout = GameEngine::MagnificationLabel(4.0f, std::nullopt);
    ASSERT_EQ(readout, "0.25 px");
    ExpectReadoutFits(readout);
}

TEST(SceneViewRulerReadoutLayoutTests, TheReadoutKeepsItsWidthAcrossOneDecadeOfZoom)
{
    for (const float scale : kContentScales)
    {
        std::optional<float> decadeWidth;
        for (const float pixelsPerUnit : kDecadePixelsPerUnit)
        {
            const std::string readout = GameEngine::MagnificationLabel(1.0f / pixelsPerUnit, std::nullopt);
            SCOPED_TRACE("content scale " + std::to_string(scale) + ", readout \"" + readout + "\"");
            IsolatedUIFixture fixture;
            if (!BuildPane(fixture, scale, readout))
            {
                if (!fixture.DeviceAvailable())
                    GTEST_SKIP() << fixture.Diagnostic();
                FAIL() << fixture.Diagnostic();
            }
            const float width = fixture.BorderBox("SceneViewRulerReadout").W;
            if (!decadeWidth)
                decadeWidth = width;
            EXPECT_NEAR(width, *decadeWidth, kWidthTolerancePx) << "the readout's box changes width inside one decade";
        }
    }
}

TEST(SceneViewRulerReadoutLayoutTests, APixelPerfectReadoutFitsItsBoxAtEveryContentScale)
{
    const std::string readout = GameEngine::MagnificationLabel(1.0f, 2);
    ASSERT_EQ(readout, "2x");
    ExpectReadoutFits(readout);
}
