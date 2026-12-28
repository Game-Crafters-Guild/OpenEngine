// A control with `display: none` on it or a container, or with visibility hidden, loses its focus at
// the next update, refuses focus from code, a press and Tab, and takes no key or text.
// `opacity: 0` and `pointer-events: none` do not hide a control from the keyboard.

#include <gtest/gtest.h>

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/TextField.h"
#include "UI/StyleProperties.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

using namespace GameEngine;

namespace
{

std::filesystem::path WriteHiddenControlStylesheet()
{
    const std::filesystem::path css = std::filesystem::temp_directory_path() / "ui_hidden_control_input.css";
    std::ofstream file(css);
    // No id rule sets display or visibility: an id rule would outrank the class rules that hide.
    file << "#root { display: flex; width: 400px; height: 40px; }\n"
         << "#group { width: 200px; height: 20px; }\n"
         << ".hidden-row-item { width: 60px; height: 20px; }\n"
         << ".display-none { display: none; }\n"
         << ".visibility-hidden { visibility: hidden; }\n"
         << ".opacity-zero { opacity: 0; }\n"
         << ".pointer-events-none { pointer-events: none; }\n"
         << ".fading { transition: background-color 1s; background-color: #000000; }\n"
         << ".recolored { background-color: #ff0000; }\n";
    return css;
}

std::unique_ptr<Button> MakeRowButton(const char* id)
{
    auto button = std::make_unique<Button>();
    button->SetId(id);
    button->AddClass("hidden-row-item");
    return button;
}

// A real UIManager with the row [#before] [#group: #control, #field] [#after]. #control counts its
// clicks and its FocusOut events.
struct HiddenControlRow
{
    std::unique_ptr<UiRgHarness> Rg;
    std::unique_ptr<UIManager> Ui;
    UIElement* Group = nullptr;
    Button* Control = nullptr;
    TextField* Field = nullptr;
    int Clicks = 0;
    int FocusOuts = 0;

    bool Build(Rendering::IDevice* dev)
    {
        Rg = std::make_unique<UiRgHarness>(dev);
        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        root->AddChild(MakeRowButton("before"));

        auto group = std::make_unique<UIElement>();
        group->SetId("group");
        auto control = MakeRowButton("control");
        control->SetOnClick([this](UIEvent&) { ++Clicks; });
        control->RegisterEventHandler(kEventFocusOut, [this](UIEvent&) { ++FocusOuts; });
        Control = control.get();
        group->AddChild(std::move(control));
        auto field = std::make_unique<TextField>();
        field->SetId("field");
        field->AddClass("hidden-row-item");
        Field = field.get();
        group->AddChild(std::move(field));
        Group = group.get();
        root->AddChild(std::move(group));

        root->AddChild(MakeRowButton("after"));
        Ui = std::make_unique<UIManager>(dev);
        Ui->SetRoot(std::move(root));
        if (!Ui->AttachStyleFromFile(WriteHiddenControlStylesheet().string()))
            return false;
        Frame();
        return true;
    }
    void Frame()
    {
        Ui->Update(0.0f, /*interactive=*/true);
        DriveUiRender(*Ui, *Rg);
    }
    // Two updates, so a test does not depend on which part of an update judges focus.
    void TwoFrames()
    {
        Frame();
        Frame();
    }
    void PressKey(int key) { Ui->OnKey(key, Input::kKeyActionPress, 0); }
    // Hides #group with `hideClass` and starts a background transition on it in the same step. The
    // updates run with no time step, so the transition runs for the whole test.
    void HideGroupWhileItFades(const char* hideClass)
    {
        Group->AddClass("fading");
        Frame();
        Group->AddClass("recolored");
        Group->AddClass(hideClass);
    }
    std::string Focus() const { return Ui->GetFocusedElementId(); }
};

} // namespace

class HiddenControlInputTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        Rendering::IDevice* dev = SharedHeadlessDevice();
        if (!dev)
            GTEST_SKIP() << "Device init failed";
        ASSERT_TRUE(m_Row.Build(dev));
    }

    HiddenControlRow m_Row;
};

// The issue's case: a button keeps focus while a path that does not move focus hides its container.
// Enter and Space then click nothing.
TEST_F(HiddenControlInputTests, EnterAndSpaceOnAFocusedButtonWhoseContainerIsHiddenClickNothing)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();
    m_Row.PressKey(Input::kKeyCode_Enter);
    ASSERT_EQ(m_Row.Clicks, 1) << "control: Enter did not click the shown focused button";

    m_Row.Group->AddClass("display-none");
    m_Row.Frame();
    m_Row.PressKey(Input::kKeyCode_Enter);
    m_Row.PressKey(Input::kKeyCode_Space);

    EXPECT_EQ(m_Row.Clicks, 1) << "a key clicked a button inside a hidden container";
}

TEST_F(HiddenControlInputTests, DisplayNoneOnTheFocusedButtonTakesFocusOffIt)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();
    ASSERT_EQ(m_Row.Focus(), "control");

    m_Row.Control->AddClass("display-none");
    m_Row.TwoFrames();

    EXPECT_EQ(m_Row.Focus(), "");
    EXPECT_EQ(m_Row.FocusOuts, 1) << "the hidden button did not hear FocusOut";
}

TEST_F(HiddenControlInputTests, DisplayNoneOnTheContainerTakesFocusOffTheButtonInsideIt)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();
    ASSERT_EQ(m_Row.Focus(), "control");

    m_Row.Group->AddClass("display-none");
    m_Row.TwoFrames();

    EXPECT_EQ(m_Row.Focus(), "");
    EXPECT_EQ(m_Row.FocusOuts, 1) << "the button in the hidden container did not hear FocusOut";
}

TEST_F(HiddenControlInputTests, VisibilityHiddenOnTheFocusedButtonTakesFocusOffIt)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();
    ASSERT_EQ(m_Row.Focus(), "control");

    m_Row.Control->AddClass("visibility-hidden");
    m_Row.TwoFrames();

    EXPECT_EQ(m_Row.Focus(), "");
}

// Visibility is inherited: a button inside a container whose visibility is hidden is hidden too.
TEST_F(HiddenControlInputTests, VisibilityHiddenOnTheContainerTakesFocusOffTheButtonInsideIt)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();
    ASSERT_EQ(m_Row.Focus(), "control");

    m_Row.Group->AddClass("visibility-hidden");
    m_Row.TwoFrames();

    EXPECT_EQ(m_Row.Focus(), "");
}

// A transparent button, or one that the pointer passes through, is still shown to the keyboard.
TEST_F(HiddenControlInputTests, OpacityZeroAndPointerEventsNoneKeepFocusAndKeys)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();

    m_Row.Control->AddClass("opacity-zero");
    m_Row.Control->AddClass("pointer-events-none");
    m_Row.TwoFrames();
    m_Row.PressKey(Input::kKeyCode_Enter);

    EXPECT_EQ(m_Row.Focus(), "control");
    EXPECT_EQ(m_Row.Clicks, 1);
}

TEST_F(HiddenControlInputTests, AHiddenTextFieldTakesNoTypedText)
{
    m_Row.Ui->SetFocusById("field");
    m_Row.Frame();
    m_Row.Ui->OnChar('a');
    ASSERT_EQ(m_Row.Field->GetValue(), "a") << "control: the shown focused field took no text";

    m_Row.Group->AddClass("display-none");
    m_Row.Frame();
    m_Row.Ui->OnChar('b');

    EXPECT_EQ(m_Row.Field->GetValue(), "a") << "a character reached a hidden text field";
}

TEST_F(HiddenControlInputTests, TabPassesOverEveryControlInsideAHiddenContainer)
{
    m_Row.Group->AddClass("display-none");
    m_Row.Frame();

    m_Row.PressKey(Input::kKeyCode_Tab);
    m_Row.Frame();
    ASSERT_EQ(m_Row.Focus(), "before");
    m_Row.PressKey(Input::kKeyCode_Tab);
    m_Row.Frame();

    EXPECT_EQ(m_Row.Focus(), "after");
}

TEST_F(HiddenControlInputTests, TabPassesOverEveryControlInsideAContainerWithVisibilityHidden)
{
    m_Row.Group->AddClass("visibility-hidden");
    m_Row.Frame();

    m_Row.PressKey(Input::kKeyCode_Tab);
    m_Row.Frame();
    ASSERT_EQ(m_Row.Focus(), "before");
    m_Row.PressKey(Input::kKeyCode_Tab);
    m_Row.Frame();

    EXPECT_EQ(m_Row.Focus(), "after");
}

TEST_F(HiddenControlInputTests, FocusFromCodeOnAHiddenButtonLeavesFocusWhereItWas)
{
    m_Row.Ui->SetFocusById("before");
    m_Row.Group->AddClass("display-none");
    m_Row.Frame();

    m_Row.Ui->SetFocusById("control");

    EXPECT_EQ(m_Row.Focus(), "before") << "focus moved to a button inside a hidden container";
}

// Focus that the hide took off the button does not come back when the button shows again.
TEST_F(HiddenControlInputTests, AButtonShownAgainDoesNotTakeFocusBack)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();
    m_Row.Group->AddClass("display-none");
    m_Row.TwoFrames();
    ASSERT_EQ(m_Row.Focus(), "");

    m_Row.Group->RemoveClass("display-none");
    m_Row.TwoFrames();

    EXPECT_EQ(m_Row.Focus(), "");
}

// Code that shows a container and focuses a button in it in the same step, before an update resolves
// the new style (a dialog that focuses its default button as it opens), keeps that focus.
TEST_F(HiddenControlInputTests, ShowingAContainerAndFocusingAButtonInItBeforeTheNextUpdateKeepsFocus)
{
    m_Row.Group->AddClass("display-none");
    m_Row.TwoFrames();

    m_Row.Group->RemoveClass("display-none");
    m_Row.Ui->SetFocusById("control");
    ASSERT_EQ(m_Row.Focus(), "control") << "focus from code was refused while the show waited for an update";
    m_Row.TwoFrames();
    m_Row.PressKey(Input::kKeyCode_Enter);

    EXPECT_EQ(m_Row.Focus(), "control");
    EXPECT_EQ(m_Row.Clicks, 1);
}

// A display value that code sets marks the layout and not the style, other than a class.
TEST_F(HiddenControlInputTests, ADisplayValueThatShowsAContainerAndAFocusInItBeforeTheNextUpdateKeepsFocus)
{
    m_Row.Group->Style().Set(Style::Display, DisplayMode::None);
    m_Row.TwoFrames();
    m_Row.Group->Style().Set(Style::Display, DisplayMode::Flex);
    m_Row.Ui->SetFocusById("control");
    m_Row.TwoFrames();
    EXPECT_EQ(m_Row.Ui->GetFocusedElementId(), "control");
}

TEST_F(HiddenControlInputTests, ALayoutChangeOfAContainerThatStaysHiddenGivesNoFocus)
{
    m_Row.Ui->SetFocusById("before");
    m_Row.Group->Style().Set(Style::Display, DisplayMode::None);
    m_Row.TwoFrames();
    m_Row.Group->Style().Set(Style::Width, StyleLength::Px(100.0f));
    m_Row.Ui->SetFocusById("control");
    m_Row.TwoFrames();
    EXPECT_EQ(m_Row.Ui->GetFocusedElementId(), "before");
}

// The display value of a container that is not display: none does not say that its control is visible.
TEST_F(HiddenControlInputTests, ALayoutChangeOfADisplayedContainerWithHiddenVisibilityGivesNoFocus)
{
    m_Row.Ui->SetFocusById("before");
    m_Row.Group->AddClass("visibility-hidden");
    m_Row.Group->Style().Set(Style::Display, DisplayMode::Flex);
    m_Row.TwoFrames();
    m_Row.Group->Style().Set(Style::Width, StyleLength::Px(100.0f));
    m_Row.Ui->SetFocusById("control");
    m_Row.TwoFrames();
    EXPECT_EQ(m_Row.Ui->GetFocusedElementId(), "before");
}

// A transition that runs on the container does not delay the hide: the next update drops the focus,
// and Enter and Space click nothing.
TEST_F(HiddenControlInputTests, AButtonInAContainerThatFadesAsItBecomesVisibilityHiddenLosesFocusAndKeysAtTheNextUpdate)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();

    m_Row.HideGroupWhileItFades("visibility-hidden");
    m_Row.Frame();
    m_Row.PressKey(Input::kKeyCode_Enter);
    m_Row.PressKey(Input::kKeyCode_Space);

    EXPECT_EQ(m_Row.Focus(), "") << "the running transition kept focus on the hidden button";
    EXPECT_EQ(m_Row.FocusOuts, 1);
    EXPECT_EQ(m_Row.Clicks, 0) << "a key clicked a button in a hidden container that fades";
}

TEST_F(HiddenControlInputTests, AFieldInAContainerThatFadesAsItBecomesVisibilityHiddenTakesNoText)
{
    m_Row.Ui->SetFocusById("field");
    m_Row.Frame();

    m_Row.HideGroupWhileItFades("visibility-hidden");
    m_Row.Frame();
    m_Row.Ui->OnChar('b');

    EXPECT_EQ(m_Row.Focus(), "");
    EXPECT_EQ(m_Row.Field->GetValue(), "") << "a character reached a hidden text field whose container fades";
}

TEST_F(HiddenControlInputTests, AButtonInAContainerThatFadesAsItBecomesDisplayNoneLosesFocusAndKeys)
{
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();

    m_Row.HideGroupWhileItFades("display-none");
    m_Row.Frame();
    m_Row.PressKey(Input::kKeyCode_Enter);
    m_Row.Frame();

    EXPECT_EQ(m_Row.Clicks, 0) << "a key clicked a button in a container that display: none hides";
    EXPECT_EQ(m_Row.Focus(), "");
}

// Focus from code on a button that a show has not resolved yet takes keys at once: a key in the same
// batch of events, before the next update, clicks it.
TEST_F(HiddenControlInputTests, AKeyRightAfterCodeShowsAContainerAndFocusesAButtonInItClicksTheButton)
{
    m_Row.Group->AddClass("display-none");
    m_Row.TwoFrames();

    m_Row.Group->RemoveClass("display-none");
    m_Row.Ui->SetFocusById("control");
    m_Row.PressKey(Input::kKeyCode_Enter);

    EXPECT_EQ(m_Row.Clicks, 1) << "the key did not reach the button that code showed and focused";
}

// A running transition keeps the container's style marked as waiting, but focus that code puts on a
// button in it while it is hidden does not outlive the next update.
TEST_F(HiddenControlInputTests, FocusFromCodeOnAButtonInAHiddenContainerThatFadesDoesNotOutliveTheNextUpdate)
{
    m_Row.HideGroupWhileItFades("visibility-hidden");
    m_Row.Frame();

    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();
    m_Row.PressKey(Input::kKeyCode_Enter);

    EXPECT_NE(m_Row.Focus(), "control");
    EXPECT_EQ(m_Row.Clicks, 0);
}

// A press and a release on a shown element whose focus proxy is in a hidden container give no focus.
TEST_F(HiddenControlInputTests, APressOnAShownElementWhoseFocusProxyIsHiddenGivesNoFocus)
{
    auto proxy = std::make_unique<UIElement>();
    proxy->AddClass("hidden-row-item");
    proxy->SetFocusProxy(m_Row.Control);
    const UIElement* proxyElement = proxy.get();
    m_Row.Ui->GetRootElement()->AddChild(std::move(proxy));
    m_Row.Group->AddClass("visibility-hidden");
    m_Row.TwoFrames();
    m_Row.Ui->OnMouseMove(proxyElement->GetLayoutX() + 5.0f, proxyElement->GetLayoutY() + 5.0f);
    m_Row.Frame();

    m_Row.Ui->OnMouseButton(0, true);
    EXPECT_EQ(m_Row.Focus(), "") << "the press gave focus to a hidden button";
    m_Row.Ui->OnMouseButton(0, false);
    EXPECT_EQ(m_Row.Focus(), "") << "the release gave focus to a hidden button";
}

// A hover handler that hides the container and changes the tree runs after the focus check of the
// update, and the cascade after event dispatch resolves the hide. Until the next check the hidden
// button still holds focus, and a key in that span does not click it.
TEST_F(HiddenControlInputTests, AKeyAfterALaterCascadeOfTheUpdateHidesTheFocusedButtonDoesNotClickIt)
{
    auto trigger = std::make_unique<UIElement>();
    trigger->AddClass("hidden-row-item");
    trigger->RegisterEventHandler(kEventMouseEnter, [this](UIEvent&) {
        m_Row.Group->AddClass("visibility-hidden");
        m_Row.Ui->GetRootElement()->AddChild(std::make_unique<UIElement>());
    });
    UIElement* triggerElement = trigger.get();
    m_Row.Ui->GetRootElement()->AddChild(std::move(trigger));
    m_Row.Ui->SetFocusById("control");
    m_Row.Frame();

    // A dirty style keeps the update off the pointer-only path, so the enter event runs in the heavy pass.
    triggerElement->MarkDirty(UIElement::StyleDirty);
    m_Row.Ui->OnMouseMove(triggerElement->GetLayoutX() + 5.0f, triggerElement->GetLayoutY() + 5.0f);
    m_Row.Frame();
    ASSERT_FALSE(m_Row.Group->GetResolvedStyle().Visual.Visible) << "the update did not cascade the hide";
    ASSERT_EQ(m_Row.Focus(), "control") << "the check saw the hide: the test does not reach the later cascade";
    m_Row.PressKey(Input::kKeyCode_Enter);

    EXPECT_EQ(m_Row.Clicks, 0) << "a key clicked a focused button that a later cascade of the update hid";
}
