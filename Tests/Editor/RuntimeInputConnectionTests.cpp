// What the game's input system is told when the editor switches game input on,
// and what it holds after game input switches off (play stops, or the Game View
// stops being the active tab). The editor keeps one runtime input system across
// play sessions and routes nothing to it while game input is off, so whatever it
// still holds is read by the next session.
#include <gtest/gtest.h>

#include "Core/WindowInputRouter.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "IsolatedUIFixture.h"
#include "Mathematics/Vector2.h"
#include "Platform/Window.h"
#include "PlayMode/RuntimeInputConnection.h"

#include <cmath>

using namespace GameEngine;

// Stop play with the pointer at the Game View's edge in a focused window, move
// it away, start play again from the keyboard: the game must not read the
// pointer as still in a focused window, or it edge-scrolls toward a pointer
// that has left.
TEST(RuntimeInputConnectionTests, TheNextSessionDoesNotInheritThePointerOrTheFocus)
{
    Input::InputSystem runtimeInput{Input::SinkRole::Gameplay};
    runtimeInput.OnMouseMove({2.0f, 300.0f});
    runtimeInput.OnWindowFocus(true);
    ASSERT_TRUE(runtimeInput.IsPointerInWindow());
    ASSERT_TRUE(runtimeInput.IsWindowFocused());

    Editor::DisconnectRuntimeInput(runtimeInput);
    runtimeInput.Update(0.016f);

    EXPECT_FALSE(runtimeInput.IsPointerInWindow());
    EXPECT_FALSE(runtimeInput.IsWindowFocused());
}

TEST(RuntimeInputConnectionTests, HeldButtonsAreReleased)
{
    Input::InputSystem runtimeInput{Input::SinkRole::Application};
    runtimeInput.OnMouseMove({10.0f, 20.0f});
    runtimeInput.OnMouseButton(Input::kMouseButton_Left, /*down=*/true, /*mods=*/0);
    runtimeInput.Update(0.016f);
    ASSERT_TRUE(runtimeInput.IsMouseButtonDown(Input::kMouseButton_Left));

    Editor::DisconnectRuntimeInput(runtimeInput);
    runtimeInput.Update(0.016f);

    EXPECT_FALSE(runtimeInput.IsMouseButtonDown(Input::kMouseButton_Left));
    EXPECT_TRUE(runtimeInput.WasMouseButtonReleased(Input::kMouseButton_Left));
}

// The window reports focus only when it changes, and the sink heard nothing
// while it was off: switching on tells it where the window stands now.
TEST(RuntimeInputConnectionTests, ConnectingReportsTheWindowsFocus)
{
    Input::InputSystem runtimeInput{Input::SinkRole::Gameplay};
    Editor::ConnectRuntimeInput(runtimeInput, /*windowFocused=*/true);
    EXPECT_TRUE(runtimeInput.IsWindowFocused());

    Editor::DisconnectRuntimeInput(runtimeInput);
    Editor::ConnectRuntimeInput(runtimeInput, /*windowFocused=*/false);
    EXPECT_FALSE(runtimeInput.IsWindowFocused());
}

// The game reads the pointer local to the Game View's viewport, in UI units (the router's map). At a UI
// scale of 1.5 the published size is the pointer's position at the viewport's far corner, and its pixels
// per unit give the pixels the Game View draws (layout size times the UI scale, rounded).
TEST(RuntimeInputConnectionTests, ThePublishedSurfaceIsTheViewportInThePointersUnitsAndPixels)
{
    constexpr float kUiScale = 1.5f;
    UITesting::IsolatedUIFixture fx;
    const bool built = fx.Build(kUiScale, R"(<uielement id="root"><uielement id="viewport"/></uielement>)",
                                R"(#root { width: 100%; height: 100%; }
#viewport { position: absolute; left: 120px; top: 60px; width: 641px; height: 361px; })");
    if (!fx.DeviceAvailable())
        GTEST_SKIP() << fx.Diagnostic();
    ASSERT_TRUE(built) << fx.Diagnostic();
    const UIElement* viewport = fx.Element("viewport");
    ASSERT_NE(viewport, nullptr);

    Input::InputSystem runtimeInput{Input::SinkRole::Gameplay};
    Editor::PublishPlaySurfaceSize(runtimeInput, *viewport, fx.Manager().GetContentScale());

    // A window with no platform window behind it has one client unit per pixel, as on Windows.
    Platform::Window window;
    const float farClientX = (viewport->GetLayoutX() + viewport->GetLayoutWidth()) * kUiScale;
    const float farClientY = (viewport->GetLayoutY() + viewport->GetLayoutHeight()) * kUiScale;
    float farX = 0.0f;
    float farY = 0.0f;
    WindowInputRouter::ClientToSurfaceLocal(&window, &fx.Manager(), viewport->GetLayoutX(), viewport->GetLayoutY(),
                                            farClientX, farClientY, farX, farY);
    const Mathematics::Vector2 size = runtimeInput.GetPlaySurfaceSize();
    EXPECT_NEAR(size.x, farX, 1e-3f);
    EXPECT_NEAR(size.y, farY, 1e-3f);
    EXPECT_FLOAT_EQ(runtimeInput.GetPlaySurfacePixelsPerUnit(), kUiScale);
    EXPECT_EQ(std::lround(size.x * runtimeInput.GetPlaySurfacePixelsPerUnit()),
              std::lround(viewport->GetLayoutWidth() * fx.Manager().GetContentScale()));
}
