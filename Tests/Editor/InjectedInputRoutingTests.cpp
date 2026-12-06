// Debug-server input injection takes the route real input takes: the UI, the editor
// InputSystem and, behind the play-pointer remap, the runtime sink that gameplay reads.
//
// These drive the real seam (InjectedInput.cpp) over a real UIManager, real
// InputSystems and the real remap transform. The window is null, so the scale
// conversion is identity and the router's own client->logical step is skipped;
// the scale itself is WindowInputRouter's contract and is covered there.
#include <gtest/gtest.h>

#include "Core/WindowInputRouter.h"
#include "DebugServer/InjectedInput.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Vector2.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <limits>
#include <memory>

using namespace GameEngine;

namespace
{
// A Game View parked away from the window origin, so a remapped coordinate is
// distinguishable from a passthrough one.
constexpr float kViewportLogicalX = 120.0f;
constexpr float kViewportLogicalY = 60.0f;

struct InjectionFixture
{
    // First member: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    std::unique_ptr<UIManager> Ui;
    Input::InputSystem EditorInput;
    Input::InputSystem RuntimeInput;
    WindowInputRouterConfig Config;
    bool PointerLocked = false; // the game holds the pointer locked

    bool Init()
    {
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            return false;
        Ui = std::make_unique<UIManager>(device);
        Config.getUi = [this]() { return Ui.get(); };
        Config.getInput = [this]() { return &EditorInput; };
        Config.getPlaySurface = [this]() {
            WindowInputRouterConfig::PlaySurface surface;
            surface.gameplaySink = &RuntimeInput;
            surface.pointerLocked = PointerLocked;
            // The transform the editor's play-surface map runs once it has
            // resolved the Game View. Only the viewport origin is supplied,
            // because resolving the panel needs a docked editor.
            surface.mapGameplayPointer = [this](float clientX, float clientY, float& playX, float& playY) {
                WindowInputRouter::ClientToSurfaceLocal(/*window=*/nullptr, Ui.get(), kViewportLogicalX,
                                                        kViewportLogicalY, clientX, clientY, playX, playY);
            };
            return surface;
        };
        return true;
    }
};
} // namespace

TEST(InjectedInputRoutingTests, InjectedMoveReachesEditorInputAndTheRemappedRuntimeSink)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }

    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), 200.0f, 150.0f);

    // The UI still receives the UI-logical coordinate it always did: the
    // coordinate contract every existing MCP caller depends on is unchanged.
    const Mathematics::Vector2 uiPosition = f.Ui->GetMousePosition();
    EXPECT_FLOAT_EQ(uiPosition.x, 200.0f);
    EXPECT_FLOAT_EQ(uiPosition.y, 150.0f);

    // The two sinks injection never used to reach.
    ASSERT_TRUE(f.EditorInput.IsPointerInWindow());
    const Mathematics::Vector2 editorPosition = f.EditorInput.GetMousePosition();
    EXPECT_FLOAT_EQ(editorPosition.x, 200.0f);
    EXPECT_FLOAT_EQ(editorPosition.y, 150.0f);

    ASSERT_TRUE(f.RuntimeInput.IsPointerInWindow());
    const Mathematics::Vector2 playPosition = f.RuntimeInput.GetMousePosition();
    EXPECT_FLOAT_EQ(playPosition.x, 200.0f - kViewportLogicalX);
    EXPECT_FLOAT_EQ(playPosition.y, 150.0f - kViewportLogicalY);
}

TEST(InjectedInputRoutingTests, InjectedButtonReachesTheRuntimeSink)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }

    Editor::InjectMouseButton(f.Config, f.Ui.get(), Input::kMouseButton_Left, /*pressed=*/true);
    f.RuntimeInput.Update(0.016f);

    EXPECT_TRUE(f.RuntimeInput.IsMouseButtonDown(Input::kMouseButton_Left));
}

TEST(InjectedInputRoutingTests, InjectedClickKeepsAModifierOnlyThePointerMaskReported)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }

    // A modifier held from before the window took focus is reported by pointer
    // event masks and by no key event, so it has no physical key state backing
    // it. An injected click carries no platform mask; passing zero would derive
    // the state away.
    WindowInputRouter::RouteMouseButton(f.Config, Input::kMouseButton_Left, /*pressed=*/true, Input::kModShift);
    WindowInputRouter::RouteMouseButton(f.Config, Input::kMouseButton_Left, /*pressed=*/false, Input::kModShift);
    ASSERT_EQ(f.Ui->GetModifierKeys(), Input::kModShift);

    Editor::InjectMouseButton(f.Config, f.Ui.get(), Input::kMouseButton_Left, /*pressed=*/true);

    EXPECT_EQ(f.Ui->GetModifierKeys(), Input::kModShift);
}

// A drag's start places the pointer: the editor and the game read no mouse delta for the jump from the
// last position, so a look held from the press does not turn by it. The drag's own steps still move.
TEST(InjectedInputRoutingTests, PlacedPointerCarriesNoMouseDeltaForTheJump)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }
    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), 200.0f, 150.0f);
    f.EditorInput.Update(0.016f);
    f.RuntimeInput.Update(0.016f);

    Editor::InjectPointerPlacement(f.Config, /*window=*/nullptr, f.Ui.get(), 600.0f, 400.0f);
    f.EditorInput.Update(0.016f);
    f.RuntimeInput.Update(0.016f);

    EXPECT_FLOAT_EQ(f.EditorInput.GetMouseDelta().x, 0.0f);
    EXPECT_FLOAT_EQ(f.EditorInput.GetMouseDelta().y, 0.0f);
    EXPECT_FLOAT_EQ(f.RuntimeInput.GetMouseDelta().x, 0.0f);
    EXPECT_FLOAT_EQ(f.RuntimeInput.GetMouseDelta().y, 0.0f);
    EXPECT_FLOAT_EQ(f.EditorInput.GetMousePosition().x, 600.0f);
    EXPECT_FLOAT_EQ(f.Ui->GetMousePosition().x, 600.0f);
    EXPECT_FLOAT_EQ(f.RuntimeInput.GetMousePosition().x, 600.0f - kViewportLogicalX);

    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), 610.0f, 400.0f);
    f.EditorInput.Update(0.016f);
    EXPECT_FLOAT_EQ(f.EditorInput.GetMouseDelta().x, 10.0f);
}

// Under a pointer lock only the game hears the placement: its delta for the jump is zero, and the editor input
// keeps the pointer in the window where it was. The UI is not checked: with a null window the move feeds it directly.
TEST(InjectedInputRoutingTests, PlacementUnderAPointerLockReachesOnlyTheLockedSink)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }
    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), 200.0f, 150.0f);
    f.PointerLocked = true;
    f.RuntimeInput.Update(0.016f);

    Editor::InjectPointerPlacement(f.Config, /*window=*/nullptr, f.Ui.get(), 600.0f, 400.0f);
    f.RuntimeInput.Update(0.016f);

    EXPECT_FLOAT_EQ(f.RuntimeInput.GetMouseDelta().x, 0.0f);
    EXPECT_FLOAT_EQ(f.RuntimeInput.GetMouseDelta().y, 0.0f);
    EXPECT_TRUE(f.EditorInput.IsPointerInWindow());
    EXPECT_FLOAT_EQ(f.EditorInput.GetMousePosition().x, 200.0f);
}

// While a grab outside the chain holds the pointer, no sink hears the placement: no leave reaches the editor
// input or the game, and the router drops the move.
TEST(InjectedInputRoutingTests, PlacementUnderAGrabHeldElsewhereReachesNoInputSink)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }
    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), 200.0f, 150.0f);
    f.Config.isPointerGrabbed = []() { return true; };

    Editor::InjectPointerPlacement(f.Config, /*window=*/nullptr, f.Ui.get(), 600.0f, 400.0f);

    EXPECT_TRUE(f.EditorInput.IsPointerInWindow());
    EXPECT_FLOAT_EQ(f.EditorInput.GetMousePosition().x, 200.0f);
    EXPECT_TRUE(f.RuntimeInput.IsPointerInWindow());
    EXPECT_FLOAT_EQ(f.RuntimeInput.GetMousePosition().x, 200.0f - kViewportLogicalX);
}

// Characterization, not a red-green guard: with a null window the direct feed
// and the routed path both deliver to the UI, so removing the unbound-config
// branch would not fail this. It pins the contract that a context wiring its own
// window callbacks (the color picker) stays clickable through injection.
TEST(InjectedInputRoutingTests, UnboundConfigStillFeedsTheUi)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }

    WindowInputRouterConfig unbound;
    Editor::InjectMouseMove(unbound, /*window=*/nullptr, f.Ui.get(), 42.0f, 24.0f);

    const Mathematics::Vector2 uiPosition = f.Ui->GetMousePosition();
    EXPECT_FLOAT_EQ(uiPosition.x, 42.0f);
    EXPECT_FLOAT_EQ(uiPosition.y, 24.0f);
}

// The narrowing that makes this reachable from a JSON request: 1e300 is an
// ordinary double, so it parses, and only the cast to float produces infinity.
TEST(InjectedInputRoutingTests, JsonRangeDoubleNarrowsToANonInjectableCoordinate)
{
    EXPECT_TRUE(Editor::IsInjectablePointerPosition(0.0f, 0.0f));
    EXPECT_TRUE(Editor::IsInjectablePointerPosition(-1.0e6f, 1.0e6f));

    EXPECT_FALSE(Editor::IsInjectablePointerPosition(static_cast<float>(1.0e300), 0.0f));
    EXPECT_FALSE(Editor::IsInjectablePointerPosition(0.0f, static_cast<float>(-1.0e300)));
    EXPECT_FALSE(Editor::IsInjectablePointerPosition(std::numeric_limits<float>::quiet_NaN(), 0.0f));
}

TEST(InjectedInputRoutingTests, NonFinitePositionReachesNoSink)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }

    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), 200.0f, 150.0f);

    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), static_cast<float>(1.0e300), 150.0f);
    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), 200.0f,
                            std::numeric_limits<float>::quiet_NaN());

    // Every sink still holds the last position that was injectable — the
    // rejected pair reached neither the UI, the editor InputSystem, nor the
    // remapped runtime sink gameplay reads.
    const Mathematics::Vector2 uiPosition = f.Ui->GetMousePosition();
    EXPECT_FLOAT_EQ(uiPosition.x, 200.0f);
    EXPECT_FLOAT_EQ(uiPosition.y, 150.0f);

    ASSERT_TRUE(f.EditorInput.IsPointerInWindow());
    const Mathematics::Vector2 editorPosition = f.EditorInput.GetMousePosition();
    EXPECT_FLOAT_EQ(editorPosition.x, 200.0f);
    EXPECT_FLOAT_EQ(editorPosition.y, 150.0f);

    ASSERT_TRUE(f.RuntimeInput.IsPointerInWindow());
    const Mathematics::Vector2 playPosition = f.RuntimeInput.GetMousePosition();
    EXPECT_FLOAT_EQ(playPosition.x, 200.0f - kViewportLogicalX);
    EXPECT_FLOAT_EQ(playPosition.y, 150.0f - kViewportLogicalY);
}

// An injected wheel carries the modifier mask the platform reports with it, so a Ctrl
// wheel reaches the UI as a Ctrl wheel (the item resize gesture) with no key press
// first. A non-finite delta reaches no sink, the modifier state included.
TEST(InjectedInputRoutingTests, InjectedScrollCarriesItsModifiersAndRefusesNonFiniteDeltas)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }
    ASSERT_EQ(f.Ui->GetModifierKeys(), 0);

    Editor::InjectScroll(f.Config, f.Ui.get(), 0.0f, std::numeric_limits<float>::quiet_NaN(), Input::kModControl);
    EXPECT_EQ(f.Ui->GetModifierKeys(), 0);

    Editor::InjectScroll(f.Config, f.Ui.get(), 0.0f, 1.0f, Input::kModControl);
    EXPECT_EQ(f.Ui->GetModifierKeys(), Input::kModControl);
}

// One injected detent over the Game View is one frame's vertical scroll delta for gameplay,
// as a real wheel is: a wheel zoom reads it on that frame and reads zero on the next.
TEST(InjectedInputRoutingTests, InjectedDetentIsOneFrameOfGameplayScroll)
{
    InjectionFixture f;
    if (!f.Init())
    {
        GTEST_SKIP() << "Device init failed";
    }
    constexpr Input::ContextId kGameplayContext = Input::HashInput("Test.Gameplay");
    constexpr Input::ActionId kZoom = Input::HashInput("Test.Gameplay.Zoom");
    Input::ActionDesc zoom{};
    zoom.id = kZoom;
    zoom.isAxis = true;
    zoom.bindings.push_back({Input::DeviceType::Mouse, Input::kMouseScrollAxisY, 1.0f});
    f.RuntimeInput.RegisterAction(kGameplayContext, zoom);
    f.RuntimeInput.PushContext(kGameplayContext);

    Editor::InjectMouseMove(f.Config, /*window=*/nullptr, f.Ui.get(), 200.0f, 150.0f);
    Editor::InjectScroll(f.Config, f.Ui.get(), /*dx=*/0.0f, /*dy=*/1.0f, /*mods=*/0);
    f.RuntimeInput.Update(0.016f);
    EXPECT_FLOAT_EQ(f.RuntimeInput.GetActionState(kZoom).value, 1.0f);

    f.RuntimeInput.Update(0.016f);
    EXPECT_FLOAT_EQ(f.RuntimeInput.GetActionState(kZoom).value, 0.0f);
}
