// The Terrain Brush tool: while it is the active tool it takes the keys its bar shows and nothing else, so a
// key it does not use reaches the Scene View's camera keys; and a held brush dabs once a frame for the time held, at
// most a quarter second a dab, and never after the release.

#include "Terrain/TerrainBrush/TerrainBrushPointerHold.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"

#include "Input/KeyCodes.h"
#include "UnusedSceneViewController.h"

#include <gtest/gtest.h>

#include <chrono>

namespace
{
using namespace GameEngine;
using GameEngine::Editor::SceneTools::SceneKeyEvent;
using GameEngine::Editor::SceneTools::TerrainBrushPointerHold;
using GameEngine::Editor::SceneTools::TerrainBrushSettings;
using GameEngine::Editor::SceneTools::TerrainBrushTool;
using GameEngine::Editor::TestStubs::UnusedSceneViewController;

SceneKeyEvent Press(int key)
{
    SceneKeyEvent event{};
    event.keyCode = static_cast<uint32_t>(key);
    event.pressed = true;
    return event;
}

} // namespace

TEST(TerrainBrushTool, TheBrushTakesItsBracketKeysAndLeavesTheOtherKeysAndChordsToTheView)
{
    TerrainBrushTool brush(UnusedSceneViewController());
    TerrainBrushSettings& settings = brush.GetSettings();
    settings.SetRadius(TerrainBrushSettings::kDefaultRadius);

    EXPECT_TRUE(brush.OnKeyEvent(Press(Input::kKeyCode_LeftBracket)));
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius - TerrainBrushSettings::kRadiusStep);
    EXPECT_TRUE(brush.OnKeyEvent(Press(Input::kKeyCode_RightBracket)));
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius);

    SceneKeyEvent chord = Press(Input::kKeyCode_LeftBracket);
    chord.ctrl = true;
    EXPECT_FALSE(brush.OnKeyEvent(chord)) << "the brush took Ctrl+[";
    SceneKeyEvent release = Press(Input::kKeyCode_LeftBracket);
    release.pressed = false;
    EXPECT_FALSE(brush.OnKeyEvent(release));
    EXPECT_FALSE(brush.OnKeyEvent(Press(Input::kKeyCode_F))) << "the brush took the view's frame key";
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius);
}

TEST(TerrainBrushPointerHold, AHeldBrushDabsOnceAFrameForTheTimeHeldWithAQuarterSecondCapAndNotAfterTheRelease)
{
    using Clock = std::chrono::steady_clock;
    using Seconds = std::chrono::duration<double>;
    const Clock::time_point start{};
    const auto at = [start](double seconds)
    { return start + std::chrono::duration_cast<Clock::duration>(Seconds(seconds)); };
    TerrainBrushPointerHold hold;
    Mathematics::WorldPosition point;
    float seconds = -1.0f;
    EXPECT_FALSE(hold.FrameDab(at(0.0), point, seconds)) << "a brush that is not held dabbed";

    hold.Press(Mathematics::WorldPosition{1.0, 0.0, 2.0});
    EXPECT_FALSE(hold.FrameDab(at(0.0), point, seconds)) << "the press's frame starts the hold's time";
    // A brush held still for one second at 60 frames a second: one dab a frame, one second in all.
    float held = 0.0f;
    for (int frame = 1; frame <= 60; ++frame)
    {
        ASSERT_TRUE(hold.FrameDab(at(frame / 60.0), point, seconds));
        held += seconds;
    }
    EXPECT_NEAR(held, 1.0f, 1e-4f);
    EXPECT_NEAR(TerrainBrushSettings{}.SculptHeight(held), TerrainBrushSettings::kDefaultSculptStrength, 1e-3f);
    EXPECT_DOUBLE_EQ(point.X, 1.0);

    // Three pointer moves in one frame make one dab, at the last point; a 2 s stall adds a quarter second.
    hold.Move(Mathematics::WorldPosition{3.0, 0.0, 2.0});
    hold.Move(Mathematics::WorldPosition{4.0, 0.0, 2.0});
    hold.Move(Mathematics::WorldPosition{5.0, 0.0, 2.0});
    ASSERT_TRUE(hold.FrameDab(at(3.0), point, seconds));
    EXPECT_FLOAT_EQ(seconds, TerrainBrushPointerHold::kMaxDabSeconds);
    EXPECT_DOUBLE_EQ(point.X, 5.0);

    hold.Release();
    EXPECT_FALSE(hold.FrameDab(at(3.5), point, seconds)) << "a frame dabbed after the release";
}
