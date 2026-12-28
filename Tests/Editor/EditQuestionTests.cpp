// AskBeforeEdit: a question before an edit of an object ends with that object. A headless UI manager holds the window
// root; no frame renders.

#include <gtest/gtest.h>

#include "Inspectors/EditWindows/EditQuestion.h"
#include "Inspectors/EditWindows/EditWindowScope.h"
#include "Panels/ConfirmActionModal.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <memory>

using namespace GameEngine;
using GameEngine::Editor::EditWindowScope;

namespace
{
class EditQuestionTests : public ::testing::Test
{
protected:
    void SetUp() override { m_Ui.SetRoot(std::make_unique<UIElement>("div")); }

    // Asks on the window root, and returns the question.
    ConfirmActionModal* Ask(EditWindowScope* scope)
    {
        Editor::AskBeforeEdit(*m_Ui.GetRootElement(), scope, {"Remove?", "The effects go too.", "Remove"},
                              [this] { ++m_Edits; });
        return Shown();
    }

    // The question on the window root after the queued work ran; null when there is none.
    ConfirmActionModal* Shown()
    {
        m_Ui.DrainDeferredActionsOnce();
        for (const auto& child : m_Ui.GetRootElement()->GetChildren())
            if (auto* question = dynamic_cast<ConfirmActionModal*>(child.get()))
                return question;
        return nullptr;
    }

    UIManager m_Ui{nullptr};
    int m_Edits = 0;
};
} // namespace

TEST_F(EditQuestionTests, AnAnswerEndsTheQuestionAndOnlyTheConfirmingOneEdits)
{
    EditWindowScope scope;
    for (EditWindowScope* const owner : {&scope, static_cast<EditWindowScope*>(nullptr)})
    {
        SCOPED_TRACE(owner ? "with a scope" : "without a scope");
        m_Edits = 0;
        ConfirmActionModal* question = Ask(owner);
        ASSERT_NE(question, nullptr);
        question->ChooseCancel();
        EXPECT_EQ(Shown(), nullptr);
        EXPECT_EQ(m_Edits, 0);

        question = Ask(owner);
        ASSERT_NE(question, nullptr);
        question->ChooseConfirm();
        EXPECT_EQ(Shown(), nullptr);
        EXPECT_EQ(m_Edits, 1);
    }
}

TEST_F(EditQuestionTests, AnAnswerForAGoneObjectEditsNothing)
{
    bool isThere = true;
    EditWindowScope scope([&isThere] { return isThere; });
    ConfirmActionModal* question = Ask(&scope);
    ASSERT_NE(question, nullptr);
    isThere = false;
    question->ChooseConfirm();
    EXPECT_EQ(m_Edits, 0);
    EXPECT_EQ(Shown(), nullptr);
}

TEST_F(EditQuestionTests, TheQuestionClosesWithItsScope)
{
    EditWindowScope scope;
    ASSERT_NE(Ask(&scope), nullptr);
    scope.CloseAll();
    EXPECT_EQ(Shown(), nullptr);
    EXPECT_EQ(m_Edits, 0);
}
