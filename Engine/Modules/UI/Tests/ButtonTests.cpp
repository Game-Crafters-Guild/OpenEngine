#include "UI/Controls/Button.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Rendering/Core/Device.h"
#include "UI/Controls/Label.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

static void Send(Button& b, EventId id, float x, float y)
{
    UIEvent e{};
    e.Id = id;
    e.X = x;
    e.Y = y;
    e.Target = &b;
    e.CurrentTarget = &b;
    b.DispatchEvent(e);
}

static void SendWithMods(Button& b, EventId id, float x, float y, int mods)
{
    UIEvent e{};
    e.Id = id;
    e.X = x;
    e.Y = y;
    e.Mods = mods;
    e.Target = &b;
    e.CurrentTarget = &b;
    b.DispatchEvent(e);
}

static bool SendWithButton(Button& b, EventId id, float x, float y, int button)
{
    UIEvent e{};
    e.Id = id;
    e.X = x;
    e.Y = y;
    e.Button = button;
    e.Target = &b;
    e.CurrentTarget = &b;
    b.DispatchEvent(e);
    return e.Handled;
}

TEST(ButtonTests, ClickOnlyOnMouseUpInside)
{
    Button b;
    UILayoutAccess::SetLastLayoutRect(b, 10, 10, 100, 40);

    int clicks = 0;
    b.RegisterEventHandler(kEventButtonClick, [&](UIEvent&)
                 { ++clicks; });

    // Down inside arms and applies the pressed visual.
    // (CSS authors style transient pressed via the :active pseudo-class;
    //  Button itself only toggles the .pressed class.)
    Send(b, kEventMouseDown, 20, 20);
    EXPECT_TRUE(b.HasClass("pressed"));

    // Up inside triggers click and clears pressed
    Send(b, kEventMouseUp, 20, 20);
    EXPECT_EQ(clicks, 1);
    EXPECT_FALSE(b.HasClass("pressed"));

    // New gesture: down inside, up outside -> no click
    Send(b, kEventMouseDown, 15, 15);
    EXPECT_TRUE(b.HasClass("pressed"));
    Send(b, kEventMouseUp, 1000, 1000); // clearly outside
    EXPECT_EQ(clicks, 1);
    EXPECT_FALSE(b.HasClass("pressed"));
}

// ---------------------------------------------------------------------------

TEST(ButtonTests, PressedClassTracksHoverWhileArmed)
{
    Button b;
    UILayoutAccess::SetLastLayoutRect(b, 0, 0, 50, 20);

    int clicks = 0;
    b.RegisterEventHandler(kEventButtonClick, [&](UIEvent&)
                 { ++clicks; });

    // Start inside -> pressed
    Send(b, kEventMouseDown, 10, 10);
    EXPECT_TRUE(b.HasClass("pressed"));

    // Move outside -> pressed removed
    Send(b, kEventMouseMove, 100, 100);
    EXPECT_FALSE(b.HasClass("pressed"));

    // Move back inside -> pressed re-applied
    Send(b, kEventMouseMove, 10, 10);
    EXPECT_TRUE(b.HasClass("pressed"));

    // Release inside -> click
    Send(b, kEventMouseUp, 10, 10);
    EXPECT_EQ(clicks, 1);
    EXPECT_FALSE(b.HasClass("pressed"));
}

// ---------------------------------------------------------------------------

// The modifier bitmask has to survive Button::OnEvent's armed mouse-up branch, which is
// what carries e.Mods into TriggerClick. ButtonClickEventTests calls TriggerClick
// directly, so only this arm covers that branch; a Ctrl+click that arrives as a plain
// click is how "save all" silently becomes "save". It does NOT cover the pointer routing
// upstream of Button::OnEvent -- GameUIHostTests owns that.
TEST(ButtonTests, ModifiersFromMouseUpReachClickSubscribers)
{
    Button b;
    UILayoutAccess::SetLastLayoutRect(b, 0, 0, 50, 20);

    int modsSeen = -1;
    b.RegisterEventHandler(kEventButtonClick, [&](UIEvent& e) { modsSeen = e.Mods; });

    SendWithMods(b, kEventMouseDown, 10, 10, 0);
    SendWithMods(b, kEventMouseUp, 10, 10, Input::kModShift | Input::kModControl);
    EXPECT_EQ(modsSeen, Input::kModShift | Input::kModControl)
        << "the mouse-up modifier bitmask did not reach the click subscriber";
}

TEST(ButtonTests, KeyboardActivationRetainsModifiersAndProgrammaticClickDefaultsToPlain)
{
    Button button;
    std::vector<int> activations;
    button.SetOnClick([&](UIEvent& event) { activations.push_back(event.Mods); });
    for (int key : {Input::kKeyCode_Enter, Input::kKeyCode_Space})
    {
        UIEvent event{};
        event.Id = kEventKeyDown;
        event.Key = key;
        event.Mods = Input::kModShift | Input::kModControl;
        event.Target = event.CurrentTarget = &button;
        button.DispatchEvent(event);
    }
    button.TriggerClick();
    EXPECT_EQ(activations, (std::vector<int>{Input::kModShift | Input::kModControl,
                                           Input::kModShift | Input::kModControl, 0}));
}

// Right-click is not a Button behaviour, and Button now has no way to be told
// otherwise. Whatever a right-click means at a given site is a ContextMenuManipulator
// attached there (ContextMenuManipulatorTests); the button itself always lets one past,
// so containers keep offering container-level context menus over their buttons.
TEST(ButtonTests, RightClickIsNeverClaimed)
{
    Button b;
    UILayoutAccess::SetLastLayoutRect(b, 0, 0, 50, 20);

    EXPECT_FALSE(SendWithButton(b, kEventMouseDown, 10, 10, 1));
    EXPECT_FALSE(b.HasClass("pressed"));
    EXPECT_FALSE(SendWithButton(b, kEventMouseUp, 10, 10, 1));
    EXPECT_FALSE(b.HasClass("pressed"));
}

namespace
{

constexpr unsigned kAllButtonDirtyFlags =
    UIElement::StyleDirty | UIElement::LayoutDirty | UIElement::VisualDirty | UIElement::ChildrenDirty |
    UIElement::SubtreeDirty | UIElement::StyleResolveDirty | UIElement::SubtreeStyleResolveDirty;
constexpr float kFrameDeltaSeconds = 0.016f;
constexpr int kConvergenceFrames = 6;

Label* FindButtonLabel(Button& button)
{
    for (const auto& child : button.GetChildren())
    {
        if (auto* label = dynamic_cast<Label*>(child.get()))
            return label;
    }
    return nullptr;
}

struct ButtonTextLayoutFixture
{
    SharedDeviceReleaseRetirement Retirement;
    Rendering::IDevice* Device = nullptr;
    std::unique_ptr<UIManager> Ui;
    Button* ActionButton = nullptr;
    Label* ButtonLabel = nullptr;

    bool Init(const std::string& initialText, const std::string& css)
    {
        Device = SharedHeadlessDevice();
        if (!Device)
            return false;
        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        auto button = std::make_unique<Button>();
        ActionButton = button.get();
        ActionButton->SetId("action");
        ActionButton->SetText(initialText);
        ButtonLabel = FindButtonLabel(*ActionButton);
        root->AddChild(std::move(button));

        Ui = std::make_unique<UIManager>(Device);
        Ui->SetRoot(std::move(root));
        Ui->SetLayoutSizeOverride(400, 300);

        Stylesheet sheet{};
        EXPECT_TRUE(UIParsing::CSSParser::ParseStylesFromString(css, sheet));
        Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));

        Ui->SetUpdateProfilingEnabled(true);
        for (int frameIndex = 0; frameIndex < kConvergenceFrames; ++frameIndex)
            Ui->Update(kFrameDeltaSeconds, /*interactive=*/false);
        return ButtonLabel != nullptr;
    }

    UIManager::UpdateProfileFrame StepAndReadProfile()
    {
        Ui->Update(kFrameDeltaSeconds, /*interactive=*/false);
        UIManager::UpdateProfileFrame frame{};
        EXPECT_TRUE(Ui->GetLastUpdateProfileFrame(frame));
        return frame;
    }
};

} // namespace

TEST(ButtonTests, SetTextWithSameTextLeavesButtonAndLabelClean)
{
    Button button;
    Label* label = FindButtonLabel(button);
    ASSERT_NE(label, nullptr);

    button.ClearDirty(kAllButtonDirtyFlags);
    label->ClearDirty(kAllButtonDirtyFlags);
    button.SetText("");
    EXPECT_EQ(button.GetText(), "");
    EXPECT_EQ(label->GetText(), "");
    EXPECT_FALSE(button.IsDirty(kAllButtonDirtyFlags));
    EXPECT_FALSE(label->IsDirty(kAllButtonDirtyFlags));

    button.SetText("Save");
    EXPECT_EQ(button.GetText(), "Save");
    EXPECT_EQ(label->GetText(), "Save");
    EXPECT_TRUE(label->IsDirty(UIElement::LayoutDirty));
    EXPECT_TRUE(label->IsDirty(UIElement::VisualDirty));
    EXPECT_TRUE(button.IsDirty(UIElement::SubtreeDirty));

    button.ClearDirty(kAllButtonDirtyFlags);
    label->ClearDirty(kAllButtonDirtyFlags);
    button.SetText("Save");
    EXPECT_FALSE(button.IsDirty(kAllButtonDirtyFlags));
    EXPECT_FALSE(label->IsDirty(kAllButtonDirtyFlags));

    button.SetText(button.GetText());
    EXPECT_FALSE(button.IsDirty(kAllButtonDirtyFlags));
    EXPECT_FALSE(label->IsDirty(kAllButtonDirtyFlags));
}

TEST(ButtonTests, SetTextWithSameTextTriggersNoRelayoutAndDifferentTextRelayouts)
{
    using SolveReason = UIManager::UpdateProfileFrame::SolveReason;

    ButtonTextLayoutFixture fixture;
    if (!fixture.Init("Go", R"(
#root { display: flex; flex-direction: row; align-items: flex-start; width: 400px; height: 300px; }
#action { display: flex; flex-direction: row; padding: 4px 8px; }
#action .button-text { font-size: 16px; }
)"))
    {
        GTEST_SKIP() << "Device init failed";
    }

    const UIManager::UpdateProfileFrame steadyFrame = fixture.StepAndReadProfile();
    ASSERT_NE(steadyFrame.IdleFrame, 0u) << "precondition: tree must settle to idle";
    ASSERT_EQ(steadyFrame.SolveReasons, 0u);

    const float widthBefore = fixture.ActionButton->GetLayoutWidth();
    ASSERT_GT(widthBefore, 0.0f);

    fixture.ActionButton->SetText("Go");
    EXPECT_FALSE(fixture.ActionButton->IsDirty(UIElement::LayoutDirty | UIElement::SubtreeDirty));
    EXPECT_FALSE(fixture.ButtonLabel->IsDirty(UIElement::LayoutDirty | UIElement::SubtreeDirty));
    const UIManager::UpdateProfileFrame noopFrame = fixture.StepAndReadProfile();
    EXPECT_NE(noopFrame.IdleFrame, 0u) << "unchanged button text must keep the frame idle";
    EXPECT_EQ(noopFrame.IdleDecline, 0u);
    EXPECT_EQ(noopFrame.SolveReasons, 0u) << "unchanged button text must trigger no layout solve";
    EXPECT_EQ(noopFrame.GenAllPrimitivesRegenCause, 0u);

    fixture.ActionButton->SetText("Go Much Further");
    EXPECT_EQ(fixture.ActionButton->GetText(), "Go Much Further");
    EXPECT_EQ(fixture.ButtonLabel->GetText(), "Go Much Further");
    const UIManager::UpdateProfileFrame changedFrame = fixture.StepAndReadProfile();
    EXPECT_EQ(changedFrame.IdleFrame, 0u);
    EXPECT_EQ(changedFrame.SolveReasons, static_cast<uint32_t>(SolveReason::LayoutInputsChanged));
    EXPECT_GT(fixture.ActionButton->GetLayoutWidth(), widthBefore);

    const UIManager::UpdateProfileFrame afterChangedFrame = fixture.StepAndReadProfile();
    EXPECT_EQ(afterChangedFrame.SolveReasons, 0u);
}

TEST(ButtonTests, SetTextOnFixedSizeButtonLabelKeepsLayoutIdle)
{
    ButtonTextLayoutFixture fixture;
    if (!fixture.Init("Ready", R"(
#root { display: flex; flex-direction: row; align-items: flex-start; width: 400px; height: 300px; }
#action { display: flex; flex-direction: row; width: 140px; height: 32px; }
#action .button-text { width: 120px; height: 24px; font-size: 16px; }
)"))
    {
        GTEST_SKIP() << "Device init failed";
    }

    ASSERT_FLOAT_EQ(fixture.ButtonLabel->GetLayoutWidth(), 120.0f);
    ASSERT_FLOAT_EQ(fixture.ButtonLabel->GetLayoutHeight(), 24.0f);
    UiRgHarness renderHarness(fixture.Device);
    DriveUiRender(*fixture.Ui, renderHarness);

    const UIManager::UpdateProfileFrame steadyFrame = fixture.StepAndReadProfile();
    ASSERT_NE(steadyFrame.IdleFrame, 0u) << "precondition: tree must settle to idle";
    ASSERT_EQ(steadyFrame.SolveReasons, 0u);

    fixture.ActionButton->SetText("Done");
    EXPECT_EQ(fixture.ActionButton->GetText(), "Done");
    EXPECT_EQ(fixture.ButtonLabel->GetText(), "Done");
    EXPECT_FALSE(fixture.ActionButton->IsDirty(UIElement::LayoutDirty));
    EXPECT_FALSE(fixture.ButtonLabel->IsDirty(UIElement::LayoutDirty));

    const UIManager::UpdateProfileFrame changedFrame = fixture.StepAndReadProfile();
    EXPECT_NE(changedFrame.IdleFrame, 0u) << "fixed-size button label text update must stay on the content-only path";
    EXPECT_EQ(changedFrame.SolveReasons, 0u) << "fixed-size button label text update must trigger no layout solve";

    DriveUiRender(*fixture.Ui, renderHarness);
    UIManager::UpdateProfileFrame renderedFrame{};
    ASSERT_TRUE(fixture.Ui->GetLastUpdateProfileFrame(renderedFrame));
    EXPECT_GE(renderedFrame.DrainItems, 1u) << "fixed-size button label text update must still drain to primitives";
    EXPECT_EQ(renderedFrame.GenAllPrimitivesRegenCause, 0u);
}
