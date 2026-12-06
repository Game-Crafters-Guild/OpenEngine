// Escape during a captured drag, through the real pointer and key routing of a UIManager: a capture that asked
// for it (UIManager::CancelCaptureOnEscape, the Slider) ends as a cancel; any other capture hears Escape as before.
// The locked drags of the number fields are PointerLockTests.cpp.

#include <gtest/gtest.h>

#include "IsolatedUIFixture.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/Splitter.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

using GameEngine::UITesting::IsolatedUIFixture;
using namespace GameEngine;

namespace
{

constexpr float kSliderStart = 0.5f;
// Two points on the 200 px slider at (100, 50), both away from the start value's thumb.
constexpr float kSliderPressX = 150.0f;
constexpr float kSliderDragX = 250.0f;
constexpr float kSliderY = 60.0f;
constexpr float kSplitterDragPx = 60.0f;

constexpr char kXml[] = R"(<uielement id="root">
  <slider id="slider"/>
  <uielement id="probe"/>
  <uielement id="split-host"><pane id="left" weight="0.5"/><splitter id="split" class="row"/><pane id="right" weight="0.5"/></uielement>
</uielement>)";
constexpr char kCss[] = R"(
#root   { width: 800px; height: 600px; }
#slider { position: absolute; left: 100px; top: 50px; width: 200px; height: 20px; }
#probe  { position: absolute; left: 400px; top: 50px; width: 100px; height: 40px; }
#split-host { position: absolute; left: 0px; top: 200px; width: 600px; height: 200px; flex-direction: row; }
#left, #right { flex-grow: 1; min-width: 0; }
#split  { width: 4px; flex-shrink: 0; }
)";

#define BUILD_OR_SKIP(fx)                                   \
    IsolatedUIFixture fx;                                   \
    {                                                       \
        const bool built_ = fx.Build(1.0f, kXml, kCss);     \
        if (!fx.DeviceAvailable())                          \
            GTEST_SKIP() << "No Vulkan device available";   \
        ASSERT_TRUE(built_) << fx.Diagnostic();             \
    }

void MoveTo(IsolatedUIFixture& fx, float x, float y)
{
    fx.Manager().OnMouseMove(x, y);
    fx.StepFrame();
}

void Press(IsolatedUIFixture& fx, float x, float y)
{
    MoveTo(fx, x, y);
    fx.Manager().OnMouseButton(0, true);
    fx.StepFrame();
}

void Release(IsolatedUIFixture& fx)
{
    fx.Manager().OnMouseButton(0, false);
    fx.StepFrame();
}

bool PressEscape(IsolatedUIFixture& fx)
{
    const bool consumed = fx.Manager().OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0);
    fx.StepFrame();
    return consumed;
}

// The slider at its start value, with its ValueChanged and cancel callbacks counted.
struct SliderProbe
{
    Slider* Control = nullptr;
    int Changed = 0;
    float LastChanged = -1.0f;
    int Cancels = 0;

    bool Attach(IsolatedUIFixture& fx, bool withCancel)
    {
        Control = dynamic_cast<Slider*>(fx.Element("slider"));
        if (!Control)
            return false;
        Control->SetValueWithoutNotify(kSliderStart);
        Control->SetOnValueChanged([this](const float& value) {
            ++Changed;
            LastChanged = value;
        });
        if (withCancel)
            Control->SetOnCancel([this] { ++Cancels; });
        fx.Settle();
        return true;
    }

    void Drag(IsolatedUIFixture& fx)
    {
        Press(fx, kSliderPressX, kSliderY);
        MoveTo(fx, kSliderDragX, kSliderY);
    }
};

} // namespace

TEST(EscapeCancelsCapture, EscapeDuringASliderDragPutsBackTheStartValueAndReportsTheCancelOnce)
{
    BUILD_OR_SKIP(fx);
    SliderProbe probe;
    ASSERT_TRUE(probe.Attach(fx, /*withCancel=*/true));
    probe.Drag(fx);
    ASSERT_GT(probe.Control->GetValue(), kSliderStart) << "the drag moved the value";

    EXPECT_TRUE(PressEscape(fx)) << "the cancel takes the key";
    Release(fx);

    EXPECT_EQ(probe.Control->GetValue(), kSliderStart);
    EXPECT_EQ(probe.Cancels, 1);
    EXPECT_EQ(probe.Changed, 0) << "the cancel callback runs in place of ValueChanged";
}

TEST(EscapeCancelsCapture, EscapeDuringASliderDragWithoutACancelCallbackAnnouncesTheStartValue)
{
    BUILD_OR_SKIP(fx);
    SliderProbe probe;
    ASSERT_TRUE(probe.Attach(fx, /*withCancel=*/false));
    probe.Drag(fx);

    PressEscape(fx);
    Release(fx);

    EXPECT_EQ(probe.Control->GetValue(), kSliderStart);
    EXPECT_EQ(probe.Changed, 1);
    EXPECT_EQ(probe.LastChanged, kSliderStart);
}

TEST(EscapeCancelsCapture, AReleasedSliderDragKeepsItsValueAndAnnouncesItOnce)
{
    BUILD_OR_SKIP(fx);
    SliderProbe probe;
    ASSERT_TRUE(probe.Attach(fx, /*withCancel=*/true));
    probe.Drag(fx);
    const float dragged = probe.Control->GetValue();

    Release(fx);

    EXPECT_EQ(probe.Control->GetValue(), dragged);
    EXPECT_EQ(probe.Changed, 1);
    EXPECT_EQ(probe.LastChanged, dragged);
    EXPECT_EQ(probe.Cancels, 0);
}

// A slider disabled during its drag ends the drag as a cancel at the release, back on its start value.
TEST(EscapeCancelsCapture, ASliderDisabledDuringItsDragPutsBackTheStartValue)
{
    BUILD_OR_SKIP(fx);
    SliderProbe probe;
    ASSERT_TRUE(probe.Attach(fx, /*withCancel=*/true));
    probe.Drag(fx);
    ASSERT_GT(probe.Control->GetValue(), kSliderStart) << "the drag moved the value";

    probe.Control->SetEnabled(false);
    Release(fx);

    EXPECT_EQ(probe.Control->GetValue(), kSliderStart);
    EXPECT_EQ(probe.Cancels, 1);
    EXPECT_EQ(probe.Changed, 0);
}

TEST(EscapeCancelsCapture, EscapeDuringARangeSliderDragPutsBackBothValues)
{
    BUILD_OR_SKIP(fx);
    SliderProbe probe;
    ASSERT_TRUE(probe.Attach(fx, /*withCancel=*/true));
    constexpr float kLow = 0.2f;
    constexpr float kHigh = 0.8f;
    probe.Control->SetRangeValuesWithoutNotify(kLow, kHigh);
    fx.Settle();
    // Press near the low thumb (0.2 of the 200 px track at x 100) and drag it toward the low end.
    constexpr float kLowThumbPressX = 140.0f;
    constexpr float kLowThumbDragX = 105.0f;
    Press(fx, kLowThumbPressX, kSliderY);
    MoveTo(fx, kLowThumbDragX, kSliderY);
    ASSERT_LT(probe.Control->GetRangeStart(), kLow) << "the drag moved the low thumb";

    PressEscape(fx);
    Release(fx);

    EXPECT_EQ(probe.Control->GetRangeStart(), kLow);
    EXPECT_EQ(probe.Control->GetValue(), kHigh);
    EXPECT_EQ(probe.Cancels, 1);
}

// The domain shrinks during the drag: the cancel clamps the start value into it.
TEST(EscapeCancelsCapture, ACancelAfterTheRangeShrankPutsBackTheStartValueInsideIt)
{
    BUILD_OR_SKIP(fx);
    SliderProbe probe;
    ASSERT_TRUE(probe.Attach(fx, /*withCancel=*/true));
    probe.Drag(fx);
    constexpr float kNewMax = 0.4f;
    probe.Control->SetMax(kNewMax);

    PressEscape(fx);
    Release(fx);

    EXPECT_EQ(probe.Control->GetValue(), kNewMax);
}

// The step changes during the drag: the cancel puts the start value on the new grid.
TEST(EscapeCancelsCapture, ACancelAfterTheStepChangedPutsBackTheStartValueOnTheGrid)
{
    BUILD_OR_SKIP(fx);
    SliderProbe probe;
    ASSERT_TRUE(probe.Attach(fx, /*withCancel=*/true));
    probe.Drag(fx);
    // The grid 0, 0.3, 0.6, 0.9: the start value 0.5 is nearest to 0.6.
    constexpr float kNewStep = 0.3f;
    constexpr float kNearestOnGrid = 0.6f;
    probe.Control->SetStep(kNewStep);

    PressEscape(fx);
    Release(fx);

    EXPECT_FLOAT_EQ(probe.Control->GetValue(), kNearestOnGrid);
}

// The splitter does not ask for the cancel: Escape reaches nothing, the drag goes on and the release ends it.
TEST(EscapeCancelsCapture, EscapeDuringASplitterDragLeavesTheDragRunning)
{
    BUILD_OR_SKIP(fx);
    auto* splitter = dynamic_cast<Splitter*>(fx.Element("split"));
    ASSERT_NE(splitter, nullptr);
    const float startX = splitter->GetLayoutX() + splitter->GetLayoutWidth() * 0.5f;
    const float y = splitter->GetLayoutY() + splitter->GetLayoutHeight() * 0.5f;

    Press(fx, startX, y);
    MoveTo(fx, startX + kSplitterDragPx, y);
    fx.Settle();
    const float afterFirstMove = splitter->GetLayoutX();
    ASSERT_GT(afterFirstMove, startX + kSplitterDragPx * 0.5f) << "the drag moved the splitter";

    EXPECT_FALSE(PressEscape(fx)) << "nothing takes the key";
    MoveTo(fx, startX + 2.0f * kSplitterDragPx, y);
    fx.Settle();
    const float afterEscape = splitter->GetLayoutX();
    EXPECT_GT(afterEscape, afterFirstMove + kSplitterDragPx * 0.5f) << "the drag goes on after Escape";

    Release(fx);
    MoveTo(fx, startX, y);
    fx.Settle();
    EXPECT_EQ(splitter->GetLayoutX(), afterEscape) << "the release ended the drag";
}

// A capture that asked for the cancel on one press does not keep it for the next press of the same element.
TEST(EscapeCancelsCapture, TheRequestEndsWithItsCapture)
{
    BUILD_OR_SKIP(fx);
    UIElement* probe = fx.Element("probe");
    ASSERT_NE(probe, nullptr);
    bool askForTheCancel = true;
    int cancels = 0;
    probe->RegisterEventHandler(kEventMouseDown, [probe](UIEvent& e) {
        e.Capture(probe);
        e.Stop();
    });
    probe->RegisterEventHandler(kEventMouseMove, [&fx, &askForTheCancel](UIEvent&) {
        if (askForTheCancel)
            fx.Manager().CancelCaptureOnEscape();
    });
    probe->RegisterEventHandler(kEventMouseCancel, [&cancels](UIEvent&) { ++cancels; });

    Press(fx, 420.0f, 60.0f);
    MoveTo(fx, 440.0f, 60.0f);
    Release(fx);
    askForTheCancel = false;
    Press(fx, 420.0f, 60.0f);
    MoveTo(fx, 440.0f, 60.0f);

    EXPECT_FALSE(PressEscape(fx));
    EXPECT_EQ(cancels, 0);
    EXPECT_EQ(fx.Manager().GetCaptureId(), probe->GetId()) << "the second press still holds its capture";
    Release(fx);
}
