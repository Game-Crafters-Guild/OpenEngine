// A quit and the open of another project ask once, for the scene and for each script with unsaved text. The open of
// another scene keeps that text. The scripts stand for each UnsavedDocumentOwner: the question knows the list only.
#include <gtest/gtest.h>

#include "EditorChangeNotifications.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Panels/Scribe/ScribeDocument.h"
#include "Panels/Scribe/ScribeWorkspace.h"
#include "Panels/Script/ScriptEditorPanel.h"
#include "Panels/Script/ScriptHistoryDocument.h"
#include "Panels/Script/ScriptTextArea.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "ScopedEditorUserDataRoot.h"
#include "ScopedProjectSource.h"
#include "ScopedReadOnlyFile.h"
#include "SharedEditorEngineTest.h"
#include "SharedHeadlessDevice.h"
#include "TestTempDir.h"
#include "UndoRedo/UndoRedoService.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include "AIECS/AiRegistry.h"
#include "Assets/AssetFileLook.h"
#include "Assets/AssetManager.h"
#include "Assets/FollowedAssetPath.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;

std::string ReadText(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void WriteText(const fs::path& path, const std::string& text)
{
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

// Another window with one unsaved file. Its save fails while `Refuses` is true.
struct TimelineWindow final : Editor::UnsavedDocumentOwner
{
    std::vector<std::string> UnsavedDocumentNames() const override
    {
        return IsSaved ? std::vector<std::string>{} : std::vector<std::string>{"Boss.timeline"};
    }
    void SaveUnsavedDocuments(UIElement*, Editor::DocumentsSaved onDone) override
    {
        IsSaved = !Refuses;
        onDone(Refuses ? std::vector<std::string>{"The disk is full."} : std::vector<std::string>{});
    }
    void DiscardUnsavedDocuments() override { IsSaved = true; }

    bool Refuses = false;
    bool IsSaved = false;
};

// The saved scenes House and Barn, and three scripts. House is open and has no unsaved change. No window shows the
// Script Editor, as after a close of its tab.
class UnsavedScriptsTests : public EditorTesting::SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        fs::create_directories(m_House.parent_path());
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
        for (const fs::path& script : {m_First, m_Second, m_Third})
            WriteText(script, "saved");
        m_Controller.AttachToRoot(m_Root, m_World, m_Notifications, &m_Undo);
        m_World.AddComponentImmediate(m_World.CreateEntity(), Components::MakeName("Lamp"));
        for (const fs::path& scene : {m_Barn, m_House})
            ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(scene));
        ASSERT_FALSE(m_Controller.IsSceneDirty());
        m_Scripts.SetUndoRedoService(&m_Undo);
        m_Text = dynamic_cast<ScriptTextArea*>(m_Scripts.FindById("ScriptEditorTextArea"_sid));
        ASSERT_NE(m_Text, nullptr);
    }

    // Leaves unsaved text in each of `scripts` and shows Third. The text comes letter by letter, as from a keyboard:
    // the panel does not hear of a SetValue.
    void ChangeScripts(const std::vector<fs::path>& scripts)
    {
        for (const fs::path& script : scripts)
        {
            ASSERT_TRUE(m_Scripts.OpenScript(script));
            m_Text->SetSelection(0, static_cast<int>(m_Text->GetValue().size()));
            for (const char letter : "typed in " + script.filename().string())
                ASSERT_TRUE(m_Text->OnChar(static_cast<unsigned char>(letter)));
        }
        ASSERT_TRUE(m_Scripts.OpenScript(m_Third));
    }

    void AskBeforeAQuit()
    {
        m_Controller.PromptSaveBefore("quitting", [this](bool) { ++m_Quits; }, {});
        ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    }

    // Gives the asset file `from` the name `to`, as a rename in the editor does.
    static void RenameAsset(const fs::path& from, const fs::path& to)
    {
        fs::rename(from, to);
        const AssetRename move{GUID::Generate(), from, to};
        EngineCore::GetInstance().GetAssetManager().AssetsRenamed.Invoke(std::span(&move, 1u));
    }

    std::string QuestionText()
    {
        const auto* message = dynamic_cast<const Label*>(m_Root.FindById("scene-save-changes-message"_sid));
        return message ? message->GetText() : std::string();
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_unsaved_scripts")};
    const fs::path m_Project = m_Folder.Path() / "Project";
    const fs::path m_House = m_Project / "Assets" / "Levels" / "House.scene";
    const fs::path m_Barn = m_Project / "Assets" / "Levels" / "Barn.scene";
    const fs::path m_First = m_Project / "Assets" / "First.cs";
    const fs::path m_Second = m_Project / "Assets" / "Second.cs";
    const fs::path m_Third = m_Project / "Assets" / "Third.cs";
    const ScopedEditorUserDataRoot m_UserData{m_Folder.Path() / "UserData"}; // the recent scenes
    EditorTesting::ScopedProjectSource m_Source;
    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    Editor::UndoRedoService m_Undo;
    UIElement m_Root{"TestRoot"};
    ScriptEditorPanel m_Scripts;
    ScriptTextArea* m_Text = nullptr;
    Editor::SceneEditorController m_Controller;
    int m_Quits = 0;
};

TEST_F(UnsavedScriptsTests, AQuitAsksOnceForTheSceneAndForEachUnsavedScript)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First, m_Second}));
    m_Controller.MarkSceneDirty();

    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    EXPECT_NE(QuestionText().find("the scene"), std::string::npos) << QuestionText();
    EXPECT_NE(QuestionText().find("First.cs and Second.cs"), std::string::npos) << QuestionText();
    EXPECT_EQ(QuestionText().find("Third.cs"), std::string::npos) << QuestionText();

    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "") << "a second question";
    EXPECT_EQ(m_Quits, 1);
    EXPECT_FALSE(m_Controller.IsSceneDirty());
    EXPECT_EQ(ReadText(m_First), "typed in First.cs");
    EXPECT_EQ(ReadText(m_Second), "typed in Second.cs");
    EXPECT_FALSE(m_Controller.ClosingProjectLosesWork());
}

// After a lost graphics device nobody can see a question. The save writes what it can and says why the rest is not
// saved.
TEST_F(UnsavedScriptsTests, ASaveWithoutAScreenSaysWhatIsNotSaved)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));
    m_Controller.MarkSceneDirty();
    {
        const TestUtils::ScopedReadOnlyFile readOnly(m_First);
        const std::string text = m_Controller.SaveAllWithoutAScreen({});
        EXPECT_NE(text.find("First.cs': "), std::string::npos) << text;
        EXPECT_NE(text.find("; the file is as it was."), std::string::npos) << text;
        EXPECT_EQ(text.find("House.scene"), std::string::npos) << text;
    }
    EXPECT_FALSE(m_Controller.IsSceneDirty());

    m_Controller.MarkSceneDirty();
    {
        const TestUtils::ScopedReadOnlyFile readOnly(m_House);
        const std::string text = m_Controller.SaveAllWithoutAScreen({});
        EXPECT_NE(text.find("House.scene"), std::string::npos) << text;
        EXPECT_EQ(text.find("First.cs"), std::string::npos) << text;
    }
    EXPECT_EQ(ReadText(m_First), "typed in First.cs");
    EXPECT_EQ(m_Controller.SaveAllWithoutAScreen({}), "");
}

// Another program changed the scene and a script. A save over them needs an answer, so each goes into a new file. The
// name is also free for a system that tells no upper case from lower case.
TEST_F(UnsavedScriptsTests, WithoutAScreenAChangedFileStaysAndTheWorkGoesBesideIt)
{
    const auto idOf = [](const fs::path& file)
    { return EngineCore::GetInstance().GetAssetManager().GetRegistry().GetAssetGUID(file); };
    const fs::path taken = m_House.parent_path() / "house (recovered).scene";
    WriteText(taken, "of the user");
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));
    m_Controller.MarkSceneDirty();
    WriteText(m_First, "of another program");
    const std::string changedScene = ReadText(m_House) + "\n";
    WriteText(m_House, changedScene);

    const std::string text = m_Controller.SaveAllWithoutAScreen({});
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "") << "a question that nobody can see";
    EXPECT_NE(text.find("House (Recovered 2).scene"), std::string::npos) << text;
    EXPECT_NE(text.find("First.cs (Recovered).txt"), std::string::npos) << text;
    EXPECT_EQ(ReadText(m_House), changedScene);
    EXPECT_EQ(ReadText(m_First), "of another program");
    EXPECT_EQ(ReadText(taken), "of the user");
    const fs::path scene = m_House.parent_path() / "House (Recovered 2).scene";
    EXPECT_NE(ReadText(scene).find("Lamp"), std::string::npos) << ReadText(scene);
    EXPECT_EQ(ReadText(m_First.parent_path() / "First.cs (Recovered).txt"), "typed in First.cs");
    EXPECT_FALSE(idOf(scene).IsNull());
    EXPECT_NE(idOf(scene), idOf(m_House)) << "two scenes with one id";

    EXPECT_FALSE(m_Controller.ClosingProjectLosesWork());
    EXPECT_EQ(m_Controller.SaveAllWithoutAScreen({}), "") << "the user cannot leave the dialog with Save Again";
}

TEST_F(UnsavedScriptsTests, WithoutAScreenAnUntitledSceneGetsAFile)
{
    m_Controller.GetDocument()->NewSceneUntitled(nullptr);
    m_World.AddComponentImmediate(m_World.CreateEntity(), Components::MakeName("Lantern"));
    m_Controller.MarkSceneDirty();

    const std::string text = m_Controller.SaveAllWithoutAScreen({});
    const fs::path file = m_Project / "Assets" / "Untitled (Recovered).scene";
    EXPECT_NE(text.find("Untitled (Recovered).scene"), std::string::npos) << text;
    EXPECT_NE(ReadText(file).find("Lantern"), std::string::npos) << ReadText(file);
    EXPECT_FALSE(m_Controller.ClosingProjectLosesWork());
}

TEST_F(UnsavedScriptsTests, AQuitWithASavedSceneAsksAboutTheScriptsAlone)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));

    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    EXPECT_NE(QuestionText().find("First.cs"), std::string::npos) << QuestionText();
    EXPECT_EQ(QuestionText().find("scene"), std::string::npos) << QuestionText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_EQ(m_Quits, 0);

    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_EQ(m_Quits, 1);
    EXPECT_EQ(ReadText(m_First), "saved");
    EXPECT_TRUE(m_Controller.ClosingProjectLosesWork()) << "the text goes with the editor, not with the answer";
}

TEST_F(UnsavedScriptsTests, OneQuestionIsForTheFilesOfEachWindow)
{
    TimelineWindow timeline;
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));

    timeline.Refuses = true;
    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    EXPECT_NE(QuestionText().find("First.cs and Boss.timeline"), std::string::npos) << QuestionText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_EQ(ReadText(m_First), "typed in First.cs");
    EXPECT_EQ(m_Quits, 0) << "the quit goes on after a save that failed";

    timeline.Refuses = false;
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges") << "the question does not come back";
    EXPECT_NE(QuestionText().find("The disk is full."), std::string::npos) << QuestionText();
    EXPECT_EQ(QuestionText().find("First.cs"), std::string::npos) << QuestionText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_TRUE(timeline.IsSaved);
    EXPECT_EQ(m_Quits, 1);
}

TEST_F(UnsavedScriptsTests, TheQuestionNamesFiveScriptsOfALongList)
{
    std::vector<fs::path> scripts;
    for (const char* name : {"A.cs", "B.cs", "C.cs", "D.cs", "E.cs", "F.cs", "G.cs"})
    {
        scripts.push_back(m_Project / "Assets" / name);
        WriteText(scripts.back(), "saved");
    }
    ASSERT_NO_FATAL_FAILURE(ChangeScripts(scripts));

    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    EXPECT_NE(QuestionText().find("A.cs, B.cs, C.cs, D.cs, E.cs and 2 more"), std::string::npos) << QuestionText();
}

TEST_F(UnsavedScriptsTests, AScriptThatChangedOnDiskAsksBeforeTheQuitReplacesIt)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First, m_Second}));
    WriteText(m_First, "of another program");

    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_EQ(m_Quits, 0);
    EXPECT_EQ(ReadText(m_First), "of another program");
    auto* conflict = dynamic_cast<SaveSceneChangesModal*>(m_Root.FindById("ChangedFileQuestion"_sid));
    ASSERT_NE(conflict, nullptr) << "the question is in a panel that no window shows";
    EXPECT_EQ(m_Scripts.GetCurrentScriptPath(), m_First);

    conflict->ChooseDontSave();
    EXPECT_EQ(m_Quits, 1);
    EXPECT_EQ(ReadText(m_First), "typed in First.cs");
    EXPECT_EQ(ReadText(m_Second), "typed in Second.cs");
}

TEST_F(UnsavedScriptsTests, AScriptThatCannotBeSavedStopsTheQuit)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));
    fs::remove(m_First);
    fs::create_directory(m_First);

    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    EXPECT_EQ(QuestionText().find("cannot write"), std::string::npos) << QuestionText();
    for (int save = 1; save <= 2; ++save)
    {
        ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
        EXPECT_EQ(m_Quits, 0);
        ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges") << "nothing on the screen says why, save " << save;
        EXPECT_NE(QuestionText().find("First.cs': the text that it holds now could not be read"), std::string::npos)
            << "save " << save << ": " << QuestionText();
    }
    EXPECT_TRUE(m_Controller.ClosingProjectLosesWork());
    const auto* conflict = dynamic_cast<SaveSceneChangesModal*>(m_Root.FindById("ChangedFileQuestion"_sid));
    EXPECT_FALSE(conflict && conflict->IsVisible()) << "the save waits for a question and did not fail";

    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_EQ(m_Quits, 1);
}

TEST_F(UnsavedScriptsTests, AnotherProjectDropsTheTextThatTheUserChoseNotToSave)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));
    const fs::path other = m_Folder.Path() / "Other";
    fs::create_directories(other);
    int opens = 0;
    ASSERT_TRUE(m_Controller.RequestProjectOpen(
        other,
        [&](bool changesDiscarded)
        {
            ++opens;
            m_Controller.CloseSceneForProjectSwitch(other, changesDiscarded);
        },
        {}));
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_NE(QuestionText().find("First.cs"), std::string::npos) << QuestionText();

    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_EQ(opens, 1);
    EXPECT_FALSE(m_Controller.ClosingProjectLosesWork()) << "the next quit asks about the closed project";
    ASSERT_TRUE(m_Scripts.OpenScript(m_First));
    EXPECT_EQ(m_Text->GetValue(), "saved");
}

TEST_F(UnsavedScriptsTests, AnotherProjectEndsTheQuestionOfAQuitBeforeIt)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));
    WriteText(m_First, "of another program");
    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    auto* conflict = dynamic_cast<SaveSceneChangesModal*>(m_Root.FindById("ChangedFileQuestion"_sid));
    ASSERT_TRUE(conflict && conflict->IsVisible());

    m_Controller.CloseSceneForProjectSwitch(m_Folder.Path() / "Other", true);
    EXPECT_FALSE(conflict->IsVisible()) << "the question about a script of the closed project is still open";
    conflict->ChooseDontSave();
    EXPECT_EQ(m_Quits, 0) << "an old answer ends the editor";
    EXPECT_EQ(ReadText(m_First), "of another program");
}

// The question holds the program, so an answer after the discard could still write the edits.
TEST_F(UnsavedScriptsTests, AnotherProjectEndsTheQuestionAboutAnAiProgram)
{
    const fs::path file = m_Project / "Assets" / "Guard.scribe";
    WriteText(file, R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Patrol" } ] } })");
    const std::string pulled = R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Stand" } ] } })";
    const AIECS::AiRegistry names;
    Editor::ScribeWorkspace workspace(&m_Undo, &names);
    workspace.Open(file);
    ASSERT_NE(workspace.GetDocument(), nullptr) << workspace.GetOpenError();
    workspace.GetDocument()->RenameState(1, "Wander");
    WriteText(file, pulled);
    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    auto* question = dynamic_cast<SaveSceneChangesModal*>(m_Root.FindById("ChangedFileQuestion"_sid));
    ASSERT_TRUE(question && question->IsVisible());

    m_Controller.CloseSceneForProjectSwitch(m_Folder.Path() / "Other", true);
    EXPECT_FALSE(question->IsVisible());
    question->ChooseDontSave();
    EXPECT_EQ(m_Quits, 0) << "an old answer ends the editor";
    EXPECT_EQ(ReadText(file), pulled) << "an old answer wrote the edits that the user chose not to save";
}

// The user renames the file of a script and of an AI program that have unsaved edits. The save writes each edit under the
// new name and makes no file under the old one.
TEST_F(UnsavedScriptsTests, TheSaveFollowsAFileThatTheUserRenamed)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));
    const fs::path program = m_Project / "Assets" / "Guard.scribe";
    WriteText(program, R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Patrol" } ] } })");
    const AIECS::AiRegistry names;
    Editor::ScribeWorkspace programs(&m_Undo, &names);
    programs.Open(program);
    ASSERT_NE(programs.GetDocument(), nullptr) << programs.GetOpenError();
    programs.GetDocument()->RenameState(1, "Wander");

    const fs::path newScript = m_Project / "Assets" / "Door.cs";
    const fs::path newProgram = m_Project / "Assets" / "Sentry.scribe";
    RenameAsset(m_First, newScript);
    RenameAsset(program, newProgram);
    ASSERT_TRUE(m_Scripts.OpenScript(newScript));
    EXPECT_EQ(m_Text->GetValue(), "typed in First.cs") << "the open made a second document of one file";
    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    EXPECT_NE(QuestionText().find("Door.cs and Sentry.scribe"), std::string::npos) << QuestionText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));

    EXPECT_EQ(m_Quits, 1);
    EXPECT_FALSE(fs::exists(m_First)) << "the script is back under its old name";
    EXPECT_EQ(ReadText(newScript), "typed in First.cs");
    EXPECT_FALSE(fs::exists(program)) << "the program is back under its old name";
    EXPECT_NE(ReadText(newProgram).find("Wander"), std::string::npos) << ReadText(newProgram);
}

// A delete of their folder takes the files of open documents, and each file is written again: by the save of its document,
// or by another program before the document opens it again. Each document then follows a rename as before.
TEST_F(UnsavedScriptsTests, ADocumentWhoseDeletedFileIsWrittenAgainFollowsARename)
{
    const fs::path assets = m_Project / "Assets";
    const fs::path programFile = assets / "Guard.scribe";
    WriteText(programFile, R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Patrol" } ] } })");
    const AIECS::AiRegistry names;
    std::string error;
    const auto saved = Editor::ScriptHistoryDocument::Open(m_First, "saved");
    const auto openedAgain = Editor::ScriptHistoryDocument::Open(m_Second, "saved");
    const auto program = Editor::ScribeDocument::Open(programFile, nullptr, &names, error);
    ASSERT_NE(program, nullptr) << error;
    Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&EngineCore::GetInstance().GetAssetManager(), assets);

    saved->MarkSaved();
    ASSERT_EQ(Editor::ScriptHistoryDocument::Open(m_Second, "written again"), openedAgain);
    fs::remove(programFile);
    ASSERT_EQ(program->Save(error), Editor::DocumentSave::Saved) << error;
    RenameAsset(m_First, assets / "Door.cs");
    RenameAsset(m_Second, assets / "Gate.cs");
    RenameAsset(programFile, assets / "Sentry.scribe");
    EXPECT_EQ(saved->GetPath(), assets / "Door.cs");
    EXPECT_EQ(openedAgain->GetPath(), assets / "Gate.cs");
    EXPECT_EQ(program->GetPath(), assets / "Sentry.scribe");
}

// A delete takes the file of an AI program with unsaved edits, and the user gives its name to another program. The save
// leaves that file and says what to do. When the name is free again, the save writes the edits.
TEST_F(UnsavedScriptsTests, AnAiProgramIsNotSavedOverTheOneThatTookItsDeletedName)
{
    const fs::path guardFile = m_Project / "Assets" / "Guard.scribe";
    const fs::path sentryFile = m_Project / "Assets" / "Sentry.scribe";
    WriteText(guardFile, R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Patrol" } ] } })");
    WriteText(sentryFile, R"({ "root": { "id": 1, "name": "Sentry", "children": [ { "id": 2, "name": "Stand" } ] } })");
    const std::string sentryText = ReadText(sentryFile);
    const AIECS::AiRegistry names;
    std::string error;
    const auto guard = Editor::ScribeDocument::Open(guardFile, nullptr, &names, error);
    ASSERT_NE(guard, nullptr) << error;
    guard->RenameState(1, "Wander");

    fs::remove(guardFile);
    Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&EngineCore::GetInstance().GetAssetManager(), guardFile);
    RenameAsset(sentryFile, guardFile);
    EXPECT_EQ(guard->Save(error), Editor::DocumentSave::Failed);
    EXPECT_NE(error.find("Another file has the name 'Guard.scribe' now"), std::string::npos) << error;
    EXPECT_EQ(ReadText(guardFile), sentryText);

    RenameAsset(guardFile, sentryFile);
    EXPECT_EQ(guard->Save(error), Editor::DocumentSave::Saved) << error;
    EXPECT_NE(ReadText(guardFile).find("Wander"), std::string::npos) << ReadText(guardFile);
    EXPECT_EQ(ReadText(sentryFile), sentryText);
}

// A pull writes the file of a program that is open without unsaved edits. The document takes the program when two reads
// agree. It keeps the last good program when the file has the marks of a merge, and the save then asks.
TEST_F(UnsavedScriptsTests, AnAiProgramWithoutEditsTakesTheTextThatAPullBrought)
{
    const fs::path file = m_Project / "Assets" / "Guard.scribe";
    const auto programText = [](const std::string& state)
    {
        return R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": ")" + state + R"(" } ] } })";
    };
    WriteText(file, programText("Patrol"));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(file).IsOk());
    const auto readsAgain = [this]
    {
        std::this_thread::sleep_for(Editor::AssetFileLook::kInterval);
        m_Controller.Update(nullptr);
    };
    const auto pull = [&](const std::string& text)
    {
        WriteText(file, text);
        const GUID guid = assets.GetRegistry().GetAssetGUID(file);
        assets.FilesChanged.Invoke(std::span(&guid, 1u));
        m_Controller.Update(nullptr);
        readsAgain();
    };
    const AIECS::AiRegistry names;
    Editor::ScribeWorkspace workspace(&m_Undo, &names);
    workspace.Open(file);
    const auto document = workspace.GetDocument();
    ASSERT_NE(document, nullptr) << workspace.GetOpenError();
    const auto state = [&] { return document->GetSource().States[1].Name; };

    pull(programText("Stand"));
    EXPECT_EQ(state(), "Patrol") << "one read is no proof that the file is whole";
    readsAgain();
    EXPECT_EQ(state(), "Stand");
    EXPECT_FALSE(document->IsDirty());

    const std::string merged = "<<<<<<< HEAD\n" + programText("Stand") + "\n=======\n" + programText("Sleep") + "\n";
    pull(merged);
    readsAgain();
    EXPECT_EQ(state(), "Stand");
    document->RenameState(1, "Wander");
    std::string error;
    EXPECT_EQ(document->Save(error), Editor::DocumentSave::ChangedOnDisk);
    EXPECT_EQ(ReadText(file), merged);
}

// The question of the quit for an AI program that changed on disk. Without a screen, the edits go beside the file.
TEST_F(UnsavedScriptsTests, AQuitDoesNotReplaceAnAiProgramThatChangedOnDisk)
{
    const fs::path file = m_Project / "Assets" / "Guard.scribe";
    WriteText(file, R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Patrol" } ] } })");
    const std::string pulled = R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Stand" } ] } })";
    const AIECS::AiRegistry names;
    Editor::ScribeWorkspace workspace(&m_Undo, &names);
    workspace.Open(file);
    ASSERT_NE(workspace.GetDocument(), nullptr) << workspace.GetOpenError();
    workspace.GetDocument()->RenameState(1, "Wander");
    WriteText(file, pulled);

    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_EQ(m_Quits, 0);
    EXPECT_EQ(ReadText(file), pulled);
    auto* question = dynamic_cast<SaveSceneChangesModal*>(m_Root.FindById("ChangedFileQuestion"_sid));
    ASSERT_NE(question, nullptr);
    question->ChooseCancel();
    EXPECT_EQ(m_Quits, 0);

    const std::string text = m_Controller.SaveAllWithoutAScreen({});
    EXPECT_NE(text.find("Guard (Recovered).scribe"), std::string::npos) << text;
    EXPECT_EQ(ReadText(file), pulled);
    EXPECT_NE(ReadText(file.parent_path() / "Guard (Recovered).scribe").find("Wander"), std::string::npos);
    EXPECT_FALSE(m_Controller.ClosingProjectLosesWork());
}

// The file of a script with unsaved text is gone, and the user gives its name to another script with unsaved text. The
// question is about the text that the panel shows, and each text has one question.
TEST_F(UnsavedScriptsTests, TwoScriptsWithOnePathHaveTheirOwnQuestions)
{
    WriteText(m_Second, "saved second");
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First, m_Second}));
    fs::remove(m_First);
    RenameAsset(m_Second, m_First);

    ASSERT_NO_FATAL_FAILURE(AskBeforeAQuit());
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    auto* conflict = dynamic_cast<SaveSceneChangesModal*>(m_Root.FindById("ChangedFileQuestion"_sid));
    ASSERT_NE(conflict, nullptr);
    EXPECT_EQ(m_Text->GetValue(), "typed in First.cs") << "the question is about another text";
    conflict->ChooseDontSave();
    EXPECT_EQ(ReadText(m_First), "typed in First.cs");

    EXPECT_EQ(m_Quits, 0) << "the text of the second script went without a question";
    EXPECT_EQ(m_Text->GetValue(), "typed in Second.cs") << "the question is about another text";
    conflict->ChooseSave();
    EXPECT_EQ(m_Quits, 1);
    EXPECT_EQ(m_Text->GetValue(), "typed in First.cs") << "the panel does not show the file";
    EXPECT_EQ(ReadText(m_First), "typed in First.cs");
    EXPECT_FALSE(m_Controller.ClosingProjectLosesWork());
}

TEST_F(UnsavedScriptsTests, TheTitleFollowsAScriptThatTheUserRenamed)
{
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "no Vulkan device, and a window without one refreshes nothing";
    UIManager window{SharedHeadlessDevice()};
    window.SetRoot(std::make_unique<UIElement>());
    auto added = std::make_unique<ScriptEditorPanel>();
    const ScriptEditorPanel& panel = *added;
    ASSERT_TRUE(added->OpenScript(m_First));
    window.GetRootElement()->AddChild(std::move(added));

    RenameAsset(m_First, m_First.parent_path() / "Door.cs");
    window.Update(1.0f);
    EXPECT_EQ(panel.GetTitle(), "Door.cs");
}

// The open of a scene clears the undo history, which held the document of a script that is not shown.
TEST_F(UnsavedScriptsTests, TheOpenOfAnotherSceneAsksNothingAndKeepsTheText)
{
    ASSERT_NO_FATAL_FAILURE(ChangeScripts({m_First}));

    m_Controller.RequestOpenScene(m_Barn, /*additive*/ false);
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "");
    ASSERT_EQ(m_Controller.GetActiveScenePath(), std::optional<fs::path>(m_Barn));

    ASSERT_TRUE(m_Scripts.OpenScript(m_First));
    EXPECT_EQ(m_Text->GetValue(), "typed in First.cs");
}
} // namespace
