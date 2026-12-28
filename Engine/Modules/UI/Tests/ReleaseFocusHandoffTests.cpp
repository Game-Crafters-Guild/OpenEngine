// A click handler that claims focus for another element during the release
// dispatch keeps that focus. The release edge's default focus assignment must
// not hand it back to the control that was pressed.
//
// The editor's top-toolbar Universal Search button is the production shape:
// its click handler opens the search dialog, which focuses its query field.

#include "IsolatedUIFixture.h"

#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

using GameEngine::UITesting::IsolatedUIFixture;

namespace
{

constexpr char kXml[] = R"(<uielement id="root">
  <button id="opener"/>
  <button id="field"/>
</uielement>)";

constexpr char kCss[] = R"(
#root { display: flex; flex-direction: column; width: 400px; height: 300px; padding: 40px; }
#opener { width: 120px; height: 40px; }
#field { width: 120px; height: 40px; }
)";

} // namespace

TEST(ReleaseFocusHandoff, ClickHandlerFocusSurvivesTheReleaseEdge)
{
    IsolatedUIFixture fx;
    const bool built = fx.Build(1.0f, kXml, kCss);
    if (!fx.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fx.Diagnostic();

    GameEngine::UIElement* opener = fx.Element("opener");
    ASSERT_NE(opener, nullptr);
    opener->RegisterEventHandler(GameEngine::kEventButtonClick, [&fx](GameEngine::UIEvent&) {
        fx.Manager().SetFocusById("field");
    });

    ASSERT_TRUE(fx.FocusViaClick("opener"));
    EXPECT_EQ(fx.Manager().GetFocusedElementId(), "field")
        << "the release edge handed focus back to the pressed button";
}

// A drag held by a non-focusable capturer (a splitter, a scrollbar thumb) ends without moving
// focus, wherever the pointer is: the release does not focus the field it ends over, even when
// the pointer drifted after the last frame and the release hit-tests again.
TEST(ReleaseFocusHandoff, ANonFocusableCaptureReleasedOverAFieldFocusesNothing)
{
    IsolatedUIFixture fx;
    const bool built = fx.Build(1.0f, R"(<uielement id="root">
  <uielement id="thumb"/>
  <textfield id="field"/>
</uielement>)", R"(
#root { display: flex; flex-direction: column; width: 400px; height: 300px; padding: 40px; }
#thumb { width: 120px; height: 20px; }
#field { width: 120px; height: 40px; }
)");
    if (!fx.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fx.Diagnostic();

    GameEngine::UIElement* thumb = fx.Element("thumb");
    GameEngine::UIElement* field = fx.Element("field");
    ASSERT_NE(thumb, nullptr);
    ASSERT_NE(field, nullptr);
    thumb->RegisterEventHandler(GameEngine::kEventMouseDown, [thumb](GameEngine::UIEvent& e) { e.Capture(thumb); });

    fx.Manager().OnMouseMove(thumb->GetLayoutX() + 5.0f, thumb->GetLayoutY() + 5.0f);
    fx.StepFrame();
    fx.Manager().OnMouseButton(0, true);
    fx.StepFrame();
    ASSERT_TRUE(fx.Manager().IsMouseCaptured());
    const float x = field->GetLayoutX() + 5.0f;
    const float y = field->GetLayoutY() + 5.0f;
    fx.Manager().OnMouseMove(x, y);
    fx.StepFrame();
    fx.Manager().OnMouseMove(x + 1.0f, y);
    fx.Manager().OnMouseButton(0, false);
    fx.StepFrame();

    EXPECT_FALSE(field->IsFocusTargetForId(fx.Manager().GetFocusedElementId()))
        << "the release of the thumb's drag focused the field under the pointer";
}

// A menu row acts at the press. The dialog that it opens covers the pointer before the release, and it gives the
// focus to its name field. The background of the dialog can have the focus too, so that its keys work.
TEST(ReleaseFocusHandoff, AReleaseOverADialogThatThePressOpenedLeavesTheFocusInItsField)
{
    IsolatedUIFixture fx;
    const bool built = fx.Build(1.0f, R"(<uielement id="root">
  <uielement id="row"/>
  <uielement id="dialog" class="closed" focusable="true"><textfield id="name"/></uielement>
</uielement>)", R"(
#root { width: 400px; height: 300px; }
#row { width: 120px; height: 20px; }
#dialog { position: absolute; left: 0px; top: 0px; width: 400px; height: 300px; padding-top: 100px; }
#name { width: 120px; height: 40px; }
.closed { display: none; }
)");
    if (!fx.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fx.Diagnostic();
    GameEngine::UIElement* const row = fx.Element("row");
    GameEngine::UIElement* const dialog = fx.Element("dialog");
    ASSERT_TRUE(row && dialog && fx.Element("name"));
    row->RegisterEventHandler(GameEngine::kEventMouseDown, [&fx, dialog](GameEngine::UIEvent&) {
        dialog->RemoveClass("closed");
        dialog->PostSafeAction([&fx] { fx.Manager().SetFocusById("name"); });
    });

    fx.Manager().OnMouseMove(row->GetLayoutX() + 5.0f, row->GetLayoutY() + 5.0f);
    fx.StepFrame();
    fx.Manager().OnMouseButton(0, true);
    fx.StepFrame();
    fx.StepFrame();
    ASSERT_EQ(fx.Manager().GetFocusedElementId(), "name") << "control: the dialog is open";
    fx.Manager().OnMouseButton(0, false);
    fx.StepFrame();

    EXPECT_EQ(fx.Manager().GetFocusedElementId(), "name") << "the release gave the focus to the background";
}

TEST(ReleaseFocusHandoff, ADragThatNobodyCapturesFocusesNoFieldThatItEndsOver)
{
    IsolatedUIFixture fx;
    const bool built = fx.Build(1.0f, R"(<uielement id="root">
  <uielement id="picture"/>
  <textfield id="field"/>
</uielement>)", R"(
#root { display: flex; flex-direction: column; width: 400px; height: 300px; padding: 40px; }
#picture { width: 120px; height: 20px; }
#field { width: 120px; height: 40px; }
)");
    if (!fx.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fx.Diagnostic();
    const GameEngine::UIElement* const picture = fx.Element("picture");
    const GameEngine::UIElement* const field = fx.Element("field");
    ASSERT_TRUE(picture && field);

    fx.Manager().OnMouseMove(picture->GetLayoutX() + 5.0f, picture->GetLayoutY() + 5.0f);
    fx.StepFrame();
    fx.Manager().OnMouseButton(0, true);
    fx.StepFrame();
    ASSERT_FALSE(fx.Manager().IsMouseCaptured());
    fx.Manager().OnMouseMove(field->GetLayoutX() + 5.0f, field->GetLayoutY() + 5.0f);
    fx.StepFrame();
    fx.Manager().OnMouseButton(0, false);
    fx.StepFrame();

    EXPECT_EQ(fx.Manager().GetFocusedElementId(), "") << "the field took the focus of a press that was not on it";
}

// The press gives no focus when its handler changes the tree. The release gives it to the row that replaced the pressed
// one under the same ID.
TEST(ReleaseFocusHandoff, ARowThatItsPressRebuildsHasTheFocusAfterTheRelease)
{
    IsolatedUIFixture fx;
    const bool built = fx.Build(1.0f, R"(<uielement id="root"><uielement id="list"/></uielement>)", R"(
#root { width: 400px; height: 300px; }
#row { width: 120px; height: 20px; }
)");
    if (!fx.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fx.Diagnostic();
    GameEngine::UIElement* const list = fx.Element("list");
    ASSERT_NE(list, nullptr);
    const auto addRow = [list] {
        auto row = std::make_unique<GameEngine::UIElement>();
        row->SetId("row");
        row->SetFocusable(true);
        list->AddChild(std::move(row));
    };
    addRow();
    GameEngine::UIElement* const pressed = list->GetChildren().front().get();
    const uint64_t pressedInstance = pressed->GetInstanceId();
    pressed->RegisterEventHandler(GameEngine::kEventMouseDown, [list, pressed, &addRow](GameEngine::UIEvent&) {
        list->PostAction([list, pressed, &addRow] {
            list->RemoveChild(pressed);
            addRow();
        });
    });
    fx.Settle();

    fx.Manager().OnMouseMove(pressed->GetLayoutX() + 5.0f, pressed->GetLayoutY() + 5.0f);
    fx.StepFrame();
    fx.Manager().OnMouseButton(0, true);
    fx.StepFrame();
    fx.StepFrame();
    ASSERT_NE(list->GetChildren().front()->GetInstanceId(), pressedInstance) << "control: the row is a new one";
    fx.Manager().OnMouseButton(0, false);
    fx.StepFrame();

    EXPECT_EQ(fx.Manager().GetFocusedElementId(), "row") << "the rebuilt row lost the focus of its press";
}
