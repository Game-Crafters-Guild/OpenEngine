// The color picker's box, bars and wheel end their drag when the press ends as a cancel: the
// test disables the element while the press is held, so the manager ends the release as a cancel
// (UIManager::DispatchMouseButtonRelease), and a later move does not change the color.

#include <gtest/gtest.h>

#include "Panels/ColorPicker.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <functional>
#include <memory>

using namespace GameEngine;

namespace
{

constexpr float kFrameSeconds = 1.0f / 60.0f;
constexpr int kSettleFrames = 3;
constexpr float kSizePx = 100.0f;

// A real UIManager with one 100 x 100 picker element at the origin: presses, moves and releases
// go through the pointer router and its hit test.
struct PickerElementHarness
{
    // First member: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    std::unique_ptr<UiRgHarness> Rg;
    std::unique_ptr<UIManager> Ui;
    UIElement* Element = nullptr;

    // False only without a Vulkan device.
    bool Build(std::unique_ptr<UIElement> element)
    {
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            return false;
        Element = element.get();
        Element->Style().Set(Style::Width, StyleLength::Px(kSizePx)).Set(Style::Height, StyleLength::Px(kSizePx));
        auto root = std::make_unique<UIElement>();
        root->AddChild(std::move(element));
        Rg = std::make_unique<UiRgHarness>(device);
        Ui = std::make_unique<UIManager>(device);
        Ui->SetLayoutSizeOverride(300, 300);
        Ui->SetRoot(std::move(root));
        for (int i = 0; i < kSettleFrames; ++i)
            Frame();
        return true;
    }
    void Frame()
    {
        Ui->Update(kFrameSeconds, /*interactive=*/true);
        DriveUiRender(*Ui, *Rg);
    }
    void MoveTo(float x, float y)
    {
        Ui->OnMouseMove(Element->GetLayoutX() + x, Element->GetLayoutY() + y);
        Frame();
    }
    void Press(bool down)
    {
        Ui->OnMouseButton(0, down);
        Frame();
    }
    // Presses at (20, 20), drags to (50, 50), ends the press as a cancel, then moves to (80, 80)
    // with the button up.
    void DragCancelThenHover()
    {
        MoveTo(20.0f, 20.0f);
        Press(true);
        MoveTo(50.0f, 50.0f);
        ASSERT_TRUE(Ui->IsMouseCaptured()) << "the element did not take the press";
        Element->SetEnabled(false);
        Frame();
        Press(false);
        ASSERT_FALSE(Ui->IsMouseCaptured()) << "the release did not end the press";
        Element->SetEnabled(true);
        Frame();
        MoveTo(80.0f, 80.0f);
    }
};

} // namespace

TEST(ColorPickerDragCancelTests, ACancelledSaturationValueDragIgnoresALaterMove)
{
    PickerElementHarness h;
    auto box = std::make_unique<ColorSVBoxElement>();
    ColorSVBoxElement* raw = box.get();
    if (!h.Build(std::move(box)))
        GTEST_SKIP() << "No device";
    int changes = 0;
    float saturation = 0.0f;
    raw->SetOnChange([&changes, &saturation](float newSaturation, float) {
        ++changes;
        saturation = newSaturation;
    });

    h.DragCancelThenHover();
    ASSERT_GE(changes, 2) << "the press did not drag the box";
    EXPECT_NEAR(saturation, 0.5f, 0.05f) << "a move with the button up changed the saturation";
}

TEST(ColorPickerDragCancelTests, ACancelledHueDragIgnoresALaterMove)
{
    PickerElementHarness h;
    auto bar = std::make_unique<HueBarElement>();
    HueBarElement* raw = bar.get();
    if (!h.Build(std::move(bar)))
        GTEST_SKIP() << "No device";
    int changes = 0;
    float hue = 0.0f;
    raw->SetOnChange([&changes, &hue](float newHue) {
        ++changes;
        hue = newHue;
    });

    h.DragCancelThenHover();
    ASSERT_GE(changes, 2) << "the press did not drag the bar";
    EXPECT_NEAR(hue, 180.0f, 18.0f) << "a move with the button up changed the hue";
}

TEST(ColorPickerDragCancelTests, ACancelledValueDragIgnoresALaterMove)
{
    PickerElementHarness h;
    auto bar = std::make_unique<ValueBarElement>();
    ValueBarElement* raw = bar.get();
    if (!h.Build(std::move(bar)))
        GTEST_SKIP() << "No device";
    int changes = 0;
    float value = 0.0f;
    raw->SetOnChange([&changes, &value](float newValue) {
        ++changes;
        value = newValue;
    });

    h.DragCancelThenHover();
    ASSERT_GE(changes, 2) << "the press did not drag the bar";
    EXPECT_NEAR(value, 0.5f, 0.05f) << "a move with the button up changed the value";
}

TEST(ColorPickerDragCancelTests, ACancelledWheelDragPutsTheColorFromThePressBackAndCommitsNothing)
{
    PickerElementHarness h;
    auto wheel = std::make_unique<ColorWheelElement>();
    ColorWheelElement* raw = wheel.get();
    raw->SetHue(30.0f);
    raw->SetSaturation(0.5f);
    if (!h.Build(std::move(wheel)))
        GTEST_SKIP() << "No device";
    int changes = 0;
    int commits = 0;
    float hue = 0.0f;
    float saturation = 0.0f;
    raw->SetOnChange([&changes, &hue, &saturation](float newHue, float newSaturation) {
        ++changes;
        hue = newHue;
        saturation = newSaturation;
    });
    raw->SetOnChangeEnd([&commits]() { ++commits; });

    h.DragCancelThenHover();
    ASSERT_GE(changes, 2) << "the press did not drag the wheel";
    EXPECT_EQ(commits, 0) << "the cancelled drag committed the color";
    EXPECT_FLOAT_EQ(hue, 30.0f) << "the last preview is not the hue from before the press";
    EXPECT_FLOAT_EQ(saturation, 0.5f) << "the last preview is not the saturation from before the press";
    EXPECT_FLOAT_EQ(raw->GetHue(), 30.0f);
    EXPECT_FLOAT_EQ(raw->GetSaturation(), 0.5f);
}

TEST(ColorPickerDragCancelTests, AReleasedSaturationValueDragKeepsTheColorItReached)
{
    PickerElementHarness h;
    auto box = std::make_unique<ColorSVBoxElement>();
    ColorSVBoxElement* raw = box.get();
    if (!h.Build(std::move(box)))
        GTEST_SKIP() << "No device";
    float saturation = 0.0f;
    raw->SetOnChange([&saturation](float newSaturation, float) { saturation = newSaturation; });

    h.MoveTo(20.0f, 20.0f);
    h.Press(true);
    h.MoveTo(50.0f, 50.0f);
    h.Press(false);
    h.MoveTo(80.0f, 80.0f);
    EXPECT_NEAR(saturation, 0.5f, 0.05f) << "the release did not end the drag on the reached color";
    EXPECT_NEAR(raw->GetSaturation(), 0.5f, 0.05f);
}
