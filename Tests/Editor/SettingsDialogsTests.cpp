// The dialogs that Settings opens: they open with the focus, so that their keys work without a click.

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Panels/SettingsDialogs/SettingsImportModal.h"
#include "Panels/SettingsDialogs/ShortcutConflictModal.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Checkbox.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

class SettingsDialogsTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        auto host = std::make_unique<UIElement>();
        m_Host = host.get();
        auto opener = std::make_unique<Button>();
        opener->SetId("opener");
        m_Opener = opener.get();
        m_Host->AddChild(std::move(opener));
        m_Ui.SetRoot(std::move(host));
        // The key opens the question, as the row of a shortcut does.
        m_Opener->RegisterEventHandler(kEventKeyDown, [this](UIEvent& e) {
            if (e.Key != Input::kKeyCode_K)
                return;
            e.Handled = true;
            m_Host->AddChild(std::make_unique<ShortcutConflictModal>(ShortcutConflictModal::Question{
                .Title = "Shortcut already in use",
                .Message = "K is already used.",
                .ReassignLabel = "Reassign",
                .Reassign = [this] { m_Answers.push_back("reassign"); },
                .Swap = {},
                .AddAlternate = {},
                .Cancel = [this] { m_Answers.push_back("cancel"); }}));
        });
        m_Ui.FocusElement(m_Opener);
    }

    void PressKey(int key)
    {
        (void)m_Ui.OnKey(key, Input::kKeyActionPress, 0);
        (void)m_Ui.OnKey(key, Input::kKeyActionRelease, 0);
        m_Ui.DrainDeferredActionsOnce();
    }

    void OpenImport()
    {
        m_Host->AddChild(std::make_unique<SettingsImportModal>(
            std::vector<std::string>{"Scene View", "Node Graph"},
            [this](const std::vector<bool>& isChosen) { m_Imports.push_back(isChosen); }));
        m_Ui.DrainDeferredActionsOnce();
    }

    bool IsDialogOpen() const { return m_Host->GetChildren().size() == 2; }

    template <typename Control>
    static Control* Find(UIElement* element, const std::string& text)
    {
        if (auto* const control = dynamic_cast<Control*>(element); control && control->GetText() == text)
            return control;
        for (const auto& child : element->GetChildren())
            if (Control* const found = Find<Control>(child.get(), text))
                return found;
        return nullptr;
    }

    UIManager m_Ui{nullptr};
    UIElement* m_Host = nullptr;
    Button* m_Opener = nullptr;
    std::vector<std::string> m_Answers;
    std::vector<std::vector<bool>> m_Imports;
};

TEST_F(SettingsDialogsTests, EscapeCancelsAShortcutConflictWithoutAClick)
{
    PressKey(Input::kKeyCode_K);
    ASSERT_TRUE(IsDialogOpen());
    PressKey(Input::kKeyCode_Escape);
    EXPECT_EQ(m_Answers, std::vector<std::string>{"cancel"});
    EXPECT_FALSE(IsDialogOpen());
}

TEST_F(SettingsDialogsTests, EachEnterKeyReassignsAShortcutConflictWithoutAClick)
{
    for (const int key : {Input::kKeyCode_Enter, Input::kKeyCode_NumPadEnter})
    {
        m_Answers.clear();
        m_Ui.FocusElement(m_Opener);
        PressKey(Input::kKeyCode_K);
        ASSERT_TRUE(IsDialogOpen()) << key;
        PressKey(key);
        EXPECT_EQ(m_Answers, std::vector<std::string>{"reassign"}) << key;
        EXPECT_FALSE(IsDialogOpen()) << key;
    }
}

TEST_F(SettingsDialogsTests, EscapeClosesTheImportWithoutAClick)
{
    OpenImport();
    ASSERT_TRUE(IsDialogOpen());
    PressKey(Input::kKeyCode_Escape);
    EXPECT_FALSE(IsDialogOpen());
    EXPECT_TRUE(m_Imports.empty());
}

TEST_F(SettingsDialogsTests, ImportGivesTheCheckedGroups)
{
    OpenImport();
    Checkbox* const nodeGraph = Find<Checkbox>(m_Host, "Node Graph");
    Button* const importButton = Find<Button>(m_Host, "Import");
    ASSERT_TRUE(nodeGraph && importButton);
    nodeGraph->SetChecked(false);
    m_Ui.FocusElement(importButton);
    PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(m_Imports, (std::vector<std::vector<bool>>{{true, false}}));
    EXPECT_FALSE(IsDialogOpen());
}

} // namespace
