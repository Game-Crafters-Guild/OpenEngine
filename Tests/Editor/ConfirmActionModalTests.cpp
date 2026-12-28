#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "UI/Controls/Button.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <memory>
#include <string>

#include <gtest/gtest.h>

namespace GameEngine
{
namespace
{

struct ConfirmModalHarness
{
    UIManager Ui{nullptr};
    UIElement* Root = nullptr;
    ConfirmActionModal* Modal = nullptr;
    int ConfirmCount = 0;
    int CancelCount = 0;
    int RootKeyDownCount = 0;

    ConfirmModalHarness()
    {
        auto root = std::make_unique<UIElement>("ConfirmModalTestRoot");
        Root = root.get();
        Root->RegisterEventHandler(kEventKeyDown, [this](UIEvent&) { ++RootKeyDownCount; });

        auto modal = std::make_unique<ConfirmActionModal>();
        Modal = modal.get();
        Modal->SetOnConfirm([this]() { ++ConfirmCount; });
        Modal->SetOnCancel([this]() { ++CancelCount; });
        Root->AddChild(std::move(modal));

        Ui.SetRoot(std::move(root));
    }
};

class ConfirmActionModalTests : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }
};

TEST_F(ConfirmActionModalTests, ShowSwallowsEnterAndNumPadEnterWithoutConfirming)
{
    ConfirmModalHarness harness;
    ASSERT_NE(harness.Modal, nullptr);
    auto* cancelBtn = dynamic_cast<Button*>(harness.Modal->FindById("confirm-action-cancel"_sid));
    ASSERT_NE(cancelBtn, nullptr);

    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();

    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 0);
    EXPECT_EQ(harness.CancelCount, 0);
    EXPECT_EQ(harness.RootKeyDownCount, 0);

    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 0);
    EXPECT_EQ(harness.CancelCount, 0);
    EXPECT_EQ(harness.RootKeyDownCount, 0);

    // On the focused Cancel each Enter is Cancel.
    harness.Ui.FocusElement(cancelBtn);
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 0);
    EXPECT_EQ(harness.CancelCount, 1);
    EXPECT_EQ(harness.RootKeyDownCount, 0);

    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    harness.Ui.DrainDeferredActionsOnce();
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 0);
    EXPECT_EQ(harness.CancelCount, 2);
    EXPECT_EQ(harness.RootKeyDownCount, 0);
}

TEST_F(ConfirmActionModalTests, ShowAllowsExplicitConfirmClickAndFocusedButtonActivation)
{
    ConfirmModalHarness harness;
    ASSERT_NE(harness.Modal, nullptr);
    auto* confirmBtn = dynamic_cast<Button*>(harness.Modal->FindById("confirm-action-confirm"_sid));
    auto* cancelBtn = dynamic_cast<Button*>(harness.Modal->FindById("confirm-action-cancel"_sid));
    ASSERT_NE(confirmBtn, nullptr);
    ASSERT_NE(cancelBtn, nullptr);

    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();

    confirmBtn->TriggerClick();
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 1);
    EXPECT_EQ(harness.CancelCount, 0);

    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    harness.Ui.FocusElement(confirmBtn);
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 2);
    EXPECT_EQ(harness.CancelCount, 0);

    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    harness.Ui.FocusElement(confirmBtn);
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 3);
    EXPECT_EQ(harness.CancelCount, 0);

    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    harness.Ui.FocusElement(cancelBtn);
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 3);
    EXPECT_EQ(harness.CancelCount, 1);

    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    harness.Ui.FocusElement(cancelBtn);
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 3);
    EXPECT_EQ(harness.CancelCount, 2);
}

// The editor has several dialogs of this class in one window. A key belongs to the one that a person sees.
TEST_F(ConfirmActionModalTests, TheSecondDialogOfAWindowGetsTheKeys)
{
    ConfirmModalHarness harness;
    auto behindOwned = std::make_unique<UIElement>("BehindTheDialog");
    UIElement& behind = *behindOwned;
    behind.SetId("behind");
    behind.SetFocusable(true);
    int keysBehind = 0;
    behind.RegisterEventHandler(kEventKeyDown, [&](UIEvent&) { ++keysBehind; });
    harness.Root->AddChild(std::move(behindOwned));
    auto secondOwned = std::make_unique<ConfirmActionModal>();
    ConfirmActionModal& second = *secondOwned;
    int confirms = 0;
    int cancels = 0;
    second.SetOnConfirm([&] { ++confirms; });
    second.SetOnCancel([&] { ++cancels; });
    harness.Root->AddChild(std::move(secondOwned));
    const auto press = [&](int key) { (void)harness.Ui.OnKey(key, Input::kKeyActionPress, 0); };

    harness.Ui.FocusElement(&behind);
    ConfirmActionModal::Notice notice;
    notice.Title = "Scene restored";
    notice.Message = "The scene was restored.";
    notice.DismissLabel = "OK";
    second.ShowNotice(notice);
    harness.Ui.DrainDeferredActionsOnce();
    press(Input::kKeyCode_Enter);
    EXPECT_FALSE(second.IsVisible()) << "Enter closes a notice";
    EXPECT_EQ(confirms, 1);

    harness.Ui.FocusElement(&behind);
    second.Show("Delete Item?", "This cannot be undone.", "Delete");
    harness.Ui.DrainDeferredActionsOnce();
    press(Input::kKeyCode_Delete);
    press(Input::kKeyCode_Enter);
    EXPECT_TRUE(second.IsVisible()) << "Enter does not confirm a question";
    press(Input::kKeyCode_Escape);
    EXPECT_FALSE(second.IsVisible());
    EXPECT_EQ(cancels, 1);
    EXPECT_EQ(confirms, 1);

    EXPECT_EQ(keysBehind, 0);
    EXPECT_EQ(harness.ConfirmCount + harness.CancelCount, 0) << "a key reached the first dialog";
}

TEST_F(ConfirmActionModalTests, EachButtonOfTheSecondDialogCanHaveTheFocus)
{
    ConfirmModalHarness harness;
    auto secondOwned = std::make_unique<ConfirmActionModal>();
    ConfirmActionModal& second = *secondOwned;
    // The search by ID finds the button of this dialog only from the dialog itself.
    auto* const cancel = dynamic_cast<Button*>(second.FindById("confirm-action-cancel"_sid));
    auto* const confirm = dynamic_cast<Button*>(second.FindById("confirm-action-confirm"_sid));
    ASSERT_TRUE(cancel && confirm);
    int confirms = 0;
    int cancels = 0;
    second.SetOnConfirm([&] { ++confirms; });
    second.SetOnCancel([&] { ++cancels; });
    harness.Root->AddChild(std::move(secondOwned));

    for (Button* const button : {cancel, confirm})
    {
        second.Show("Revert Scene?", "Your changes are lost.", "Revert");
        harness.Ui.DrainDeferredActionsOnce();
        harness.Ui.FocusElement(button);
        (void)harness.Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0);
        EXPECT_FALSE(second.IsVisible());
    }
    EXPECT_EQ(cancels, 1);
    EXPECT_EQ(confirms, 1);
    EXPECT_EQ(harness.ConfirmCount + harness.CancelCount, 0) << "a key reached the first dialog";
}

TEST_F(ConfirmActionModalTests, TabGoesRoundTheTwoButtons)
{
    ConfirmModalHarness harness;
    auto behind = std::make_unique<Button>();
    behind->SetId("behind");
    harness.Root->AddChild(std::move(behind));

    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    harness.Ui.DrainDeferredActionsOnce();

    for (const char* const next : {"confirm-action-cancel", "confirm-action-confirm", "confirm-action-cancel"})
    {
        (void)harness.Ui.OnKey(Input::kKeyCode_Tab, Input::kKeyActionPress, 0);
        EXPECT_EQ(harness.Ui.GetFocusedElementId(), next);
    }
}

TEST_F(ConfirmActionModalTests, ShowAndShowNoticeResetNoticeModeInBothDirections)
{
    ConfirmModalHarness harness;
    ASSERT_NE(harness.Modal, nullptr);

    // Show -> ShowNotice: notice mode allows Enter and NumPadEnter on button or backdrop.
    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 0);

    ConfirmActionModal::Notice notice{};
    notice.Title = "Notice";
    notice.Message = "Something happened.";
    notice.DismissLabel = "OK";

    harness.Modal->ShowNotice(notice);
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 1);

    harness.Modal->ShowNotice(notice);
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 2);

    harness.Modal->ShowNotice(notice);
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    ASSERT_FALSE(harness.Modal->GetChildren().empty());
    harness.Ui.FocusElement(harness.Modal->GetChildren().front().get());
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 3);

    harness.Modal->ShowNotice(notice);
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();
    harness.Ui.FocusElement(harness.Modal->GetChildren().front().get());
    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 4);

    // ShowNotice -> Show: confirmation mode clears notice state so backdrop Enter does not confirm.
    harness.Modal->Show("Delete Item?", "This cannot be undone.", "Delete");
    ASSERT_TRUE(harness.Modal->IsVisible());
    harness.Ui.DrainDeferredActionsOnce();

    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 4);
    EXPECT_EQ(harness.CancelCount, 0);

    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 4);
    EXPECT_EQ(harness.CancelCount, 0);

    EXPECT_TRUE(harness.Ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
    EXPECT_FALSE(harness.Modal->IsVisible());
    EXPECT_EQ(harness.ConfirmCount, 4);
    EXPECT_EQ(harness.CancelCount, 1);
}

// The question before a scene closes saves at Enter. With the focus on another button, each Enter presses that button.
TEST_F(ConfirmActionModalTests, EnterOnTheFocusedDontSaveDoesNotSave)
{
    for (const int key : {Input::kKeyCode_Enter, Input::kKeyCode_NumPadEnter})
    {
        SCOPED_TRACE(key == Input::kKeyCode_Enter ? "Enter" : "Enter of the number pad");
        UIManager ui{nullptr};
        auto owned = std::make_unique<SaveSceneChangesModal>("test");
        SaveSceneChangesModal& modal = *owned;
        ui.SetRoot(std::move(owned));
        std::string answer;
        modal.SetOnSave([&answer]() { answer += "save"; });
        modal.SetOnDontSave([&answer]() { answer += "do not save"; });
        modal.Show("Save scene?", "The scene has unsaved changes.");
        ui.DrainDeferredActionsOnce();
        UIElement* const dontSave = modal.FindById("test-save-changes-dont-save"_sid);
        ASSERT_NE(dontSave, nullptr);
        ui.FocusElement(dontSave);
        EXPECT_TRUE(ui.OnKey(key, Input::kKeyActionPress, 0));
        EXPECT_EQ(answer, "do not save");
        EXPECT_FALSE(modal.IsVisible());
    }
}

TEST_F(ConfirmActionModalTests, SceneRevertConfirmationIgnoresEnterAndNumPadEnter)
{
    UIManager ui{nullptr};
    ui.SetRoot(std::make_unique<UIElement>("TestRoot"));
    UIElement* root = ui.GetRootElement();
    ASSERT_NE(root, nullptr);

    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::SceneEditorController controller;
    controller.AttachToRoot(*root, world, notifications, nullptr);
    ASSERT_NE(controller.GetDocument(), nullptr);
    controller.GetDocument()->MarkDirty();

    controller.RequestRevertScene();
    ASSERT_EQ(controller.GetActiveModalKind(), "revertScene");
    ui.DrainDeferredActionsOnce();

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_EQ(controller.GetActiveModalKind(), "revertScene");
    EXPECT_TRUE(controller.IsSceneDirty());

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_EQ(controller.GetActiveModalKind(), "revertScene");
    EXPECT_TRUE(controller.IsSceneDirty());

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    EXPECT_TRUE(controller.IsSceneDirty());
}

// A notice with a button is a question there: only its own button runs the action. The other one is Cancel, or has the
// label that the notice gives it.
TEST_F(ConfirmActionModalTests, ANoticeWithAButtonAsksInTheSceneDialog)
{
    UIManager ui{nullptr};
    ui.SetRoot(std::make_unique<UIElement>("TestRoot"));
    ASSERT_NE(ui.GetRootElement(), nullptr);
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::SceneEditorController controller;
    controller.AttachToRoot(*ui.GetRootElement(), world, notifications, nullptr);
    const auto* cancelButton =
        dynamic_cast<const Button*>(ui.GetRootElement()->FindById("confirm-action-cancel"_sid));
    ASSERT_NE(cancelButton, nullptr);
    int runs = 0;
    int cancels = 0;
    const Editor::SceneViewNoticeAction action{"Delete Without Undo", "Deletes it", [&runs]() { ++runs; }};
    const Editor::SceneViewNoticeAction close{"Close", {}, [&cancels]() { ++cancels; }};

    controller.ShowNoticeQuestion("Not deleted", "The disk is full.", action, close);
    EXPECT_EQ(cancelButton->GetText(), "Close");
    EXPECT_EQ(controller.GetActiveModalKind(), "noticeQuestion");
    EXPECT_FALSE(controller.RespondToActiveModal("ok", nullptr));
    EXPECT_TRUE(controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_EQ(runs, 0);
    EXPECT_EQ(cancels, 1);
    EXPECT_TRUE(controller.GetActiveModalKind().empty());

    controller.ShowNoticeQuestion("Not deleted", "The disk is full.", action, {});
    EXPECT_EQ(cancelButton->GetText(), "Cancel");
    EXPECT_TRUE(controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_EQ(runs, 0) << "Cancel deletes the files without an undo";
    controller.ShowNoticeQuestion("Not deleted", "The disk is full.", action, {});
    EXPECT_TRUE(controller.RespondToActiveModal("confirm", nullptr));
    EXPECT_EQ(runs, 1);
    EXPECT_EQ(cancels, 1);
}

} // namespace
} // namespace GameEngine
