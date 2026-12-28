// The question about unsaved changes. Each Animation window has one, so an editor window can have two with the same
// IDs. The hidden one comes first here.

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "InspectorLayoutFixture.h"
#include "Panels/SaveSceneChangesModal.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

class SaveSceneChangesModalTests : public ::testing::Test
{
  protected:
    void Build()
    {
        auto root = std::make_unique<UIElement>();
        AddQuestion(*root, "first");
        m_Second = &AddQuestion(*root, "second");
        m_Fixture.UseEditorTheme = true;
        const bool isBuilt = m_Fixture.Build(std::move(root));
        if (!m_Fixture.Device)
            GTEST_SKIP() << m_Fixture.Diagnostic;
        ASSERT_TRUE(isBuilt) << m_Fixture.Diagnostic;
    }

    SaveSceneChangesModal& AddQuestion(UIElement& root, const std::string& window)
    {
        auto made = std::make_unique<SaveSceneChangesModal>("animation");
        SaveSceneChangesModal& question = *made;
        question.SetOnSave([this, window] { m_Answers.push_back(window + ": save"); });
        question.SetOnDontSave([this, window] { m_Answers.push_back(window + ": don't save"); });
        question.SetOnCancel([this, window] { m_Answers.push_back(window + ": cancel"); });
        root.AddChild(std::move(made));
        return question;
    }

    void Show(SaveSceneChangesModal& question)
    {
        question.Show("Unsaved Changes", "Save them first?");
        Frame();
    }

    void Press(int key)
    {
        (void)m_Fixture.Ui->OnKey(key, Input::kKeyActionPress, 0);
        (void)m_Fixture.Ui->OnKey(key, Input::kKeyActionRelease, 0);
        Frame();
    }

    void Frame() { m_Fixture.Ui->Update(1.0f / 60.0f, /*interactive=*/true); }

    InspectorLayoutTesting::InspectorLayoutFixture m_Fixture;
    SaveSceneChangesModal* m_Second = nullptr;
    std::vector<std::string> m_Answers;
};

// In the order of the buttons.
const std::vector<std::string> kAnswersOfTheSecond = {"second: don't save", "second: cancel", "second: save"};

TEST_F(SaveSceneChangesModalTests, TabReachesEachButtonOfTheSecondQuestionOfAWindow)
{
    ASSERT_NO_FATAL_FAILURE(Build());
    if (IsSkipped())
        return;
    for (int tabs = 1; tabs <= 3; ++tabs)
    {
        Show(*m_Second);
        for (int i = 0; i < tabs; ++i)
            Press(Input::kKeyCode_Tab);
        Press(Input::kKeyCode_Enter);
    }
    EXPECT_EQ(m_Answers, kAnswersOfTheSecond);
}

TEST_F(SaveSceneChangesModalTests, EachButtonOfTheSecondQuestionOfAWindowCanHaveTheFocus)
{
    ASSERT_NO_FATAL_FAILURE(Build());
    if (IsSkipped())
        return;
    // The search by ID finds the buttons of this question only from the question itself, before it shows.
    UIElement* const buttons[] = {m_Second->FindById("animation-save-changes-dont-save"_sid),
                                  m_Second->FindById("animation-save-changes-cancel"_sid),
                                  m_Second->FindById("animation-save-changes-save"_sid)};
    for (UIElement* const button : buttons)
    {
        ASSERT_NE(button, nullptr);
        Show(*m_Second);
        m_Fixture.Ui->FocusElement(button);
        Frame();
        Press(Input::kKeyCode_Enter);
    }
    EXPECT_EQ(m_Answers, kAnswersOfTheSecond);
}

} // namespace
