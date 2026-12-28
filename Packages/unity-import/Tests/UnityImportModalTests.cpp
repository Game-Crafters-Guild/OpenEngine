#include "UnityImportModal.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/TextField.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>

using namespace GameEngine;

TEST(UnityImportModalTests, OpensWithTheFocusInTheBundleFieldAndEscapeClosesIt)
{
    UIManager ui{nullptr};
    auto dialog = std::make_unique<UnityImportModal>();
    UnityImportModal& modal = *dialog;
    auto root = std::make_unique<UIElement>();
    root->AddChild(std::move(dialog));
    ui.SetRoot(std::move(root));

    modal.Show();
    ui.DrainDeferredActionsOnce();

    const std::string focusId = ui.GetFocusedElementId();
    ASSERT_FALSE(focusId.empty()) << "the dialog opened without the focus";
    const auto* const field = dynamic_cast<const TextField*>(ui.GetRootElement()->FindById(HashStringId(focusId)));
    ASSERT_NE(field, nullptr) << "the focus is on '" << focusId << "'";
    EXPECT_EQ(field->GetValue(), "") << "the first field is the one for the bundle, which starts empty";

    (void)ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0);
    EXPECT_EQ(modal.Style().Get(Style::Display), DisplayMode::None);
}
