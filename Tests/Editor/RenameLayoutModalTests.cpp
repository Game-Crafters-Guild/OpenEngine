// The dialog that renames a layout, a curve preset or an animation file: what counts as the answer of the person.

#include "Core/Application.h"
#include "Core/Engine.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "InspectorLayoutFixture.h"
#include "Panels/RenameLayoutModal.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine
{
namespace
{

class RenameLayoutModalTests : public ::testing::Test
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

    void SetUp() override
    {
        m_Modal.SetOnCommit([this](const std::string& name) { m_Names.push_back(name); });
        m_Modal.SetOnCancel([this]() { ++m_CancelCount; });
        m_Name = dynamic_cast<TextField*>(m_Modal.FindById("rename-layout-name"_sid));
        ASSERT_NE(m_Name, nullptr);
        m_Editor = EditorTesting::FindFirst<TextInput>(*m_Name);
        ASSERT_NE(m_Editor, nullptr);
    }

    // The dialog opens for "Walk", and the person types "a" in place of it.
    void OpenAndTypeALetter()
    {
        m_Names.clear();
        m_CancelCount = 0;
        m_Modal.Show("Rename", "Walk");
        SendFocus(kEventFocusIn);
        m_Editor->SelectAll();
        m_Editor->OnChar(static_cast<unsigned int>('a'));
        ASSERT_EQ(m_Name->GetValue(), "a");
    }

    void SendFocus(EventId event)
    {
        UIEvent focus{};
        focus.Id = event;
        focus.Target = m_Name;
        focus.CurrentTarget = m_Name;
        m_Name->DispatchEvent(focus);
    }

    // The same click takes the focus out of the name, and the dialog hears of that after the click.
    void ClickButton(StringId id)
    {
        auto* button = dynamic_cast<Button*>(m_Modal.FindById(id));
        ASSERT_NE(button, nullptr);
        button->TriggerClick();
        SendFocus(kEventFocusOut);
    }

    RenameLayoutModal m_Modal;
    TextField* m_Name = nullptr;
    TextInput* m_Editor = nullptr;
    std::vector<std::string> m_Names;
    int m_CancelCount = 0;
};

TEST_F(RenameLayoutModalTests, CancelAndEscapeRenameNothingAfterAnEditOfTheName)
{
    ASSERT_NO_FATAL_FAILURE(OpenAndTypeALetter());
    ASSERT_NO_FATAL_FAILURE(ClickButton("rename-layout-cancel"_sid));
    EXPECT_TRUE(m_Names.empty()) << "Cancel renamed it to " << m_Names.front();
    EXPECT_EQ(m_CancelCount, 1);
    EXPECT_FALSE(m_Modal.IsVisible());

    ASSERT_NO_FATAL_FAILURE(OpenAndTypeALetter());
    m_Name->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    EXPECT_TRUE(m_Names.empty()) << "Escape is no answer";
    EXPECT_EQ(m_Name->GetValue(), "Walk") << "the first Escape gives the name back";
    EXPECT_TRUE(m_Modal.IsVisible());
}

TEST_F(RenameLayoutModalTests, EnterAndTheRenameButtonGiveTheNameOnce)
{
    ASSERT_NO_FATAL_FAILURE(OpenAndTypeALetter());
    m_Name->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    m_Name->OnKey(Input::kKeyCode_Enter, 0, nullptr); // a held key comes again
    EXPECT_EQ(m_Names, std::vector<std::string>{"a"});
    EXPECT_FALSE(m_Modal.IsVisible());

    ASSERT_NO_FATAL_FAILURE(OpenAndTypeALetter());
    ASSERT_NO_FATAL_FAILURE(ClickButton("rename-layout-rename"_sid));
    EXPECT_EQ(m_Names, std::vector<std::string>{"a"});
    EXPECT_FALSE(m_Modal.IsVisible());
}

// Both Enter keys rename from the name. With the focus on Cancel neither of them does.
TEST_F(RenameLayoutModalTests, EnterOnCancelRenamesNothing)
{
    for (const int key : {Input::kKeyCode_Enter, Input::kKeyCode_NumPadEnter})
    {
        SCOPED_TRACE(key == Input::kKeyCode_Enter ? "Enter" : "Enter of the number pad");
        UIManager ui(nullptr);
        auto ownedModal = std::make_unique<RenameLayoutModal>();
        RenameLayoutModal& modal = *ownedModal;
        ui.SetRoot(std::move(ownedModal));
        std::vector<std::string> names;
        modal.SetOnCommit([&names](const std::string& name) { names.push_back(name); });
        for (const bool isOnCancel : {true, false})
        {
            modal.Show("Rename", "Walk");
            ui.DrainDeferredActionsOnce();
            ui.OnChar('a');
            if (isOnCancel)
                ui.FocusElement(modal.FindById("rename-layout-cancel"_sid));
            ui.OnKey(key, Input::kKeyActionPress, 0);
            EXPECT_EQ(names, isOnCancel ? std::vector<std::string>{} : std::vector<std::string>{"a"});
        }
    }
}

// The layouts, each Animation window and the curve presets have a dialog of their own in the same editor window. The
// hidden one comes first here.
class SecondRenameDialogTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        auto root = std::make_unique<UIElement>();
        root->AddChild(std::make_unique<RenameLayoutModal>());
        auto secondOwned = std::make_unique<RenameLayoutModal>();
        m_Second = secondOwned.get();
        m_Second->SetOnCommit([this](const std::string& name) { m_Answers.push_back(name); });
        m_Second->SetOnCancel([this] { m_Answers.push_back("cancel"); });
        root->AddChild(std::move(secondOwned));
        m_Fixture.UseEditorTheme = true;
        const bool isBuilt = m_Fixture.Build(std::move(root));
        if (!m_Fixture.Device)
            GTEST_SKIP() << m_Fixture.Diagnostic;
        ASSERT_TRUE(isBuilt) << m_Fixture.Diagnostic;
    }

    // Opens the second dialog, types "Run" over the old name, goes on with Tab and presses Enter.
    void AnswerAfterTabs(int tabs)
    {
        m_Second->Show("Rename", "Walk");
        Frame();
        for (const char letter : {'R', 'u', 'n'})
            (void)m_Fixture.Ui->OnChar(static_cast<unsigned int>(letter));
        for (int i = 0; i < tabs; ++i)
            Press(Input::kKeyCode_Tab);
        Press(Input::kKeyCode_Enter);
    }

    void Press(int key)
    {
        (void)m_Fixture.Ui->OnKey(key, Input::kKeyActionPress, 0);
        (void)m_Fixture.Ui->OnKey(key, Input::kKeyActionRelease, 0);
        Frame();
    }

    void Frame() { m_Fixture.Ui->Update(1.0f / 60.0f, /*interactive=*/true); }

    InspectorLayoutTesting::InspectorLayoutFixture m_Fixture;
    RenameLayoutModal* m_Second = nullptr;
    std::vector<std::string> m_Answers;
};

TEST_F(SecondRenameDialogTests, TheNameFieldTakesTheNameAndTabReachesBothButtons)
{
    AnswerAfterTabs(0);
    AnswerAfterTabs(1);
    AnswerAfterTabs(2);
    EXPECT_EQ(m_Answers, (std::vector<std::string>{"Run", "cancel", "Run"}));
}

} // namespace
} // namespace GameEngine
