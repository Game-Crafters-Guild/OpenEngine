// The keys that answer a question with three buttons. The accent shows which button Enter presses, and in a question
// that loses data that button is Cancel.
#include <gtest/gtest.h>

#include "EditorChangeNotifications.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "ScopedEditorUserDataRoot.h"
#include "ScopedProjectSource.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"
#include "UIElementSearch.h"
#include "UnsavedDocuments/ChangedFileQuestion.h"

#include "ECS/World.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/Button.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;

class QuestionKeysTests : public GameEngine::EditorTesting::SharedEditorEngineTest
{
  protected:
    QuestionKeysTests() { m_Ui.SetRoot(std::make_unique<UIElement>("TestRoot")); }

    UIElement& Root() { return *m_Ui.GetRootElement(); }

    // The dialog takes the focus after the event that opened it.
    void Press(int key)
    {
        m_Ui.DrainDeferredActionsOnce();
        (void)m_Ui.OnKey(key, Input::kKeyActionPress, 0);
        (void)m_Ui.OnKey(key, Input::kKeyActionRelease, 0);
    }

    // Presses Enter in the question that shows. The button that gets the click must be the only one with the accent, and
    // its text must be `label`.
    void ExpectEnterPressesTheAccentButton(const std::string& label)
    {
        std::vector<SaveSceneChangesModal*> questions;
        ::EditorTesting::CollectAll(Root(), questions);
        std::erase_if(questions, [](const SaveSceneChangesModal* question) { return !question->IsVisible(); });
        ASSERT_EQ(questions.size(), 1u);
        std::vector<Button*> buttons;
        ::EditorTesting::CollectAll(*questions.front(), buttons);
        std::vector<Button*> accented;
        for (Button* const button : buttons)
        {
            if (button->HasClass("primary"))
                accented.push_back(button);
            EXPECT_NE(button->HasClass("primary"), button->HasClass("secondary")) << button->GetText();
            button->RegisterEventHandler(kEventButtonClick, [this, button](UIEvent&) { m_Pressed = button; });
        }
        ASSERT_EQ(accented.size(), 1u);
        EXPECT_EQ(accented.front()->GetText(), label);
        m_Pressed = nullptr;
        Press(Input::kKeyCode_Enter);
        EXPECT_EQ(m_Pressed, accented.front()) << "Enter does not press the button with the accent";
    }

    UIManager m_Ui{nullptr};
    const Button* m_Pressed = nullptr;
};

// One window asks each question of its owner, so the accent must also go back.
TEST_F(QuestionKeysTests, TheAccentGoesWithTheAnswerOfEnter)
{
    auto owned = std::make_unique<SaveSceneChangesModal>("test");
    SaveSceneChangesModal& question = *owned;
    Root().AddChild(std::move(owned));
    for (const bool savingLosesData : {false, true, false})
    {
        question.Show("Save changes?", "The scene has unsaved changes.", {.SaveLosesData = savingLosesData});
        ExpectEnterPressesTheAccentButton(savingLosesData ? "Cancel" : "Save");
    }
}

TEST_F(QuestionKeysTests, EnterCancelsTheQuestionAboutAFileThatChangedOnDisk)
{
    (void)Editor::AskAboutChangedFile(Root(), "Graph", "Wall.graph", {});
    ExpectEnterPressesTheAccentButton("Cancel");
}

// The scene Levels/House.scene is open and has a change that is not saved.
class SceneQuestionKeysTests : public QuestionKeysTests
{
  protected:
    void SetUp() override
    {
        fs::create_directories(m_House.parent_path());
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
        m_Controller.AttachToRoot(Root(), m_World, m_Notifications, nullptr);
    }

    void Open(const std::string& text)
    {
        std::ofstream(m_House, std::ios::binary | std::ios::trunc) << text;
        Editor::SceneDocumentManager& document = *m_Controller.GetDocument();
        ASSERT_TRUE(document.OpenSceneReplace(m_House));
        while (document.IsSceneBuildInProgress())
            document.PumpSceneBuild(std::chrono::milliseconds(100));
        document.MarkDirty();
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_question_keys")};
    const fs::path m_Project = m_Folder.Path() / "Project";
    const fs::path m_House = m_Project / "Assets" / "Levels" / "House.scene";
    const ScopedEditorUserDataRoot m_UserData{m_Folder.Path() / "UserData"}; // the recent scenes
    GameEngine::EditorTesting::ScopedProjectSource m_Source;
    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    Editor::SceneEditorController m_Controller;
};

TEST_F(SceneQuestionKeysTests, EnterSavesTheSceneBeforeANewOne)
{
    ASSERT_NO_FATAL_FAILURE(Open("[scene name=\"House\" version=1]\n\n[entity id=\"lamp\"]\n"));
    m_Controller.RequestNewScene();
    m_Controller.Update(nullptr);
    ExpectEnterPressesTheAccentButton("Save");
}

TEST_F(SceneQuestionKeysTests, EnterCancelsTheSaveOfAnIncompletelyLoadedScene)
{
    ASSERT_NO_FATAL_FAILURE(
        Open("[scene name=\"House\" version=1]\n\n[entity id=\"lamp\"]\nTransform.noSuchProperty = 7\n"));
    m_Controller.RequestSaveScene();
    ExpectEnterPressesTheAccentButton("Cancel");
    EXPECT_TRUE(m_Controller.IsSceneDirty());
}

TEST_F(SceneQuestionKeysTests, EnterOpensSaveAsForASceneThatChangedOnDisk)
{
    ASSERT_NO_FATAL_FAILURE(Open("[scene name=\"House\" version=1]\n\n[entity id=\"lamp\"]\n"));
    std::ofstream(m_House, std::ios::binary | std::ios::trunc) << "[scene name=\"House\" version=1]\n";
    m_Controller.RequestSaveScene();
    ExpectEnterPressesTheAccentButton("Save As...");
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
}
} // namespace
