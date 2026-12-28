// Another program, such as a pull, changes the file of the open scene. A save replaces that file only after an answer
// of the user, or with the force of a tool. A file that a game saved is replaced by no save.
#include <gtest/gtest.h>

#include "EditorChangeNotifications.h"
#include "EngineLogCapture.h"
#include "SaveSceneAsDialog.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "Scene/SceneWorldSnapshot.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedEditorUserDataRoot.h"
#include "ScopedProjectSource.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/TextureDropOnMeshCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "AssetCore/AssetEvents.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECS/WorldTestAccess.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Engine/Rendering/RenderServices.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Logger/Logger.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/SceneIO.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextArea.h"
#include "UI/Controls/TextField.h"
#include "UI/Interaction/DismissablePopup.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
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

// The saved scene Levels/House.scene holds "Lamp" and is open in the editor. The object "Door" is not saved.
class SceneSaveChangedSceneTests : public EditorTesting::SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        fs::create_directories(m_House.parent_path());
        fs::create_directories(m_Slot.parent_path());
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
        m_Controller.AttachToRoot(m_Root, m_World, m_Notifications, &m_History);
        Add("Lamp");
        ASSERT_TRUE(Document().SaveAs(m_House)) << Document().GetLastSaveFailure().value_or("");
        Add("Door");
        Notice() = {};
    }

    Editor::SceneDocumentManager& Document() { return *m_Controller.GetDocument(); }

    void Add(const char* name)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, Components::MakeName(name));
        m_World.AddComponentImmediate(entity, Components::Transform{});
        Document().MarkDirty();
    }

    // Another program adds the object `name` to the file of the open scene.
    void AddByAnotherProgram(const std::string& name)
    {
        std::ofstream(m_House, std::ios::binary | std::ios::app)
            << "\n[entity id=\"" << name << "\"]\nName.value = \"" << name << "\"\n";
        ASSERT_TRUE(HouseHas(name));
    }

    // The file watcher reports the scene file, and the editor looks at it until two reads agree.
    void ReportHouse()
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        assets.GetEventDispatcher().DispatchEvent(
            AssetEvents::AssetModified(assets.GetRegistry().GetAssetGUID(m_House), AssetType::Scene, m_House));
        LookAtHouse();
    }

    void LookAtHouse()
    {
        m_Controller.Update(nullptr);
        ReadHouseAgain();
        ReadHouseAgain();
    }

    // The next frame that reads the scene file.
    void ReadHouseAgain()
    {
        std::this_thread::sleep_for(Editor::AssetFileLook::kInterval);
        m_Controller.Update(nullptr);
    }

    // A folder in place of the file does not read on any system, as a file that another program holds on Windows.
    void PutAFolderInPlaceOfHouse()
    {
        fs::remove(m_House);
        fs::create_directory(m_House);
    }

    void WriteHouse(const std::string& text)
    {
        if (fs::is_directory(m_House))
            fs::remove(m_House);
        std::ofstream(m_House, std::ios::binary | std::ios::trunc) << text;
    }

    // A game saves its world to `file` at the simulation tick `tick`, as the engine writes it. Returns the bytes of the
    // file.
    static std::string SaveAGame(const fs::path& file, uint64 tick)
    {
        ECS::World game;
        const ECS::EntityHandle hero = game.CreateEntity();
        game.AddComponentImmediate(hero, Components::MakeName("Hero"));
        game.AddComponentImmediate(hero, Components::Transform{});
        game.GetSimulationClock().Restore(tick);
        const Scene::SceneIOResult saved = Scene::WriteSceneFile(game, file, {.writeSimulationTick = true});
        EXPECT_TRUE(saved) << saved.Error->message;
        return ReadText(file);
    }

    // Opens the saved game m_Slot, or the autosave `backup` of it, and adds the object "Door", which is not saved.
    void OpenTheSavedGame(const fs::path& backup = {})
    {
        ASSERT_TRUE(backup.empty() ? Document().OpenSceneReplace(m_Slot) : Document().OpenSceneRecovered(backup, m_Slot));
        while (Document().IsSceneBuildInProgress())
            Document().PumpSceneBuild(std::chrono::milliseconds(100));
        Add("Door");
    }

    static constexpr const char* kMakeAScene = "This is a saved game. Use Save As to make a scene of it.";
    static constexpr const char* kChooseAnotherName = "This is a saved game. Choose another name.";

    static Editor::TestStubs::RecordedStandingNotice& Notice() { return Editor::TestStubs::ChangedSceneFileNotice(); }

    bool HouseHas(const std::string& name) const
    {
        return ReadText(m_House).find("\"" + name + "\"") != std::string::npos;
    }

    std::string QuestionText()
    {
        const auto* message = dynamic_cast<const Label*>(m_Root.FindById("scene-save-changes-message"_sid));
        return message ? message->GetText() : std::string();
    }

    // Asks for another scene, and saves with Ctrl+S while "Save changes?" waits. The save has a question of its own.
    void SaveBehindAnOpen(std::string_view question)
    {
        const fs::path other = m_House.parent_path() / "Porch.scene";
        fs::copy_file(m_House, other);
        ASSERT_TRUE(m_Controller.RequestOpenScene(other, /*additive=*/false));
        m_Controller.Update(nullptr);
        ASSERT_TRUE(m_Controller.IsSceneChangeAwaitingAnswer());
        m_Controller.RequestSaveScene();
        ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
        ASSERT_NE(QuestionText().find(question), std::string::npos) << QuestionText();
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_changed_scene")};
    const fs::path m_Project = m_Folder.Path() / "Project";
    const fs::path m_House = m_Project / "Assets" / "Levels" / "House.scene";
    const fs::path m_Slot = m_Folder.Path() / "Saves" / "Slot1.scene"; // a game keeps its files outside of the project
    const ScopedEditorUserDataRoot m_UserData{m_Folder.Path() / "UserData"}; // the recent scenes
    EditorTesting::ScopedProjectSource m_Source;
    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    Editor::UndoRedoService m_History;
    UIElement m_Root{"TestRoot"};
    Editor::SceneEditorController m_Controller;
};

TEST_F(SceneSaveChangedSceneTests, ASaveReplacesAChangedSceneFileOnlyWhenTheCallerSaysSo)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    EXPECT_FALSE(Document().Save());
    EXPECT_TRUE(HouseHas("Stove")) << "the save replaced the file of the other program";
    EXPECT_TRUE(Document().IsDirty());
    ASSERT_TRUE(Document().GetLastSaveFailure().has_value()) << "the user gets no word";
    EXPECT_NE(Document().GetLastSaveFailure()->find("this file changed on disk"), std::string::npos)
        << *Document().GetLastSaveFailure();

    EXPECT_TRUE(Document().Save(Editor::DegradedSavePolicy::SaveAnyway));
    EXPECT_TRUE(HouseHas("Door"));
    EXPECT_FALSE(HouseHas("Stove"));
    EXPECT_TRUE(Document().Save()) << "the file is the one that the editor wrote last";
}

// A branch switch there and back writes the same text at a new time.
TEST_F(SceneSaveChangedSceneTests, ASaveAsksNothingForTheSameTextWithANewWriteTime)
{
    const std::string saved = ReadText(m_House);
    const fs::file_time_type before = fs::last_write_time(m_House);
    std::ofstream(m_House, std::ios::binary | std::ios::trunc) << saved;
    fs::last_write_time(m_House, before + std::chrono::seconds(2));
    EXPECT_TRUE(Document().Save()) << Document().GetLastSaveFailure().value_or("");
    EXPECT_TRUE(HouseHas("Door"));
}

TEST_F(SceneSaveChangedSceneTests, ASaveAsKeepsBothVersions)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    EXPECT_FALSE(Document().SaveAs(m_House)) << "the same save, with the path in the call";
    EXPECT_TRUE(HouseHas("Stove"));

    const fs::path mine = m_House.parent_path() / "Mine.scene";
    ASSERT_TRUE(Document().SaveAs(mine)) << Document().GetLastSaveFailure().value_or("");
    EXPECT_TRUE(HouseHas("Stove"));
    EXPECT_NE(ReadText(mine).find("\"Door\""), std::string::npos);
    EXPECT_TRUE(Document().Save()) << "the next save goes to the new file";
}

TEST_F(SceneSaveChangedSceneTests, ASaveAsksBeforeItReplacesAChangedScene)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    m_Controller.RequestSaveScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_NE(QuestionText().find("House.scene"), std::string::npos) << QuestionText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_TRUE(HouseHas("Stove")) << "Cancel wrote the file";

    // Enter chooses the same button as "save".
    m_Controller.RequestSaveScene();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));

    m_Controller.RequestSaveScene();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty());
    EXPECT_TRUE(HouseHas("Door")) << "Replace wrote nothing";
    EXPECT_FALSE(m_Controller.IsSceneDirty());
}

// Ctrl+S reaches the editor behind "Save changes?". The question of the save takes that dialog, so the scene change that
// waited does not go on, and a later Save As is only a save.
TEST_F(SceneSaveChangedSceneTests, TheQuestionAboutAChangedFileEndsTheSceneChangeThatWaited)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ASSERT_NO_FATAL_FAILURE(SaveBehindAnOpen("House.scene"));
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr)); // "Replace"
    EXPECT_TRUE(HouseHas("Door"));
    m_Controller.RequestSaveSceneAs();
    EXPECT_FALSE(m_Controller.IsSceneChangeAwaitingAnswer()) << "this Save As opens the other scene";
}

TEST_F(SceneSaveChangedSceneTests, TheQuestionAboutUnappliedLinesEndsTheSceneChangeThatWaited)
{
    WriteHouse(ReadText(m_House) + "Name.noSuchField = 1\n");
    ASSERT_TRUE(Document().OpenSceneReplace(m_House));
    while (Document().IsSceneBuildInProgress())
        Document().PumpSceneBuild(std::chrono::milliseconds(100));
    ASSERT_GT(Document().CountLinesThatASaveLoses(), 0u);
    Add("Door");
    ASSERT_NO_FATAL_FAILURE(SaveBehindAnOpen("did not apply"));
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    m_Controller.RequestSaveSceneAs();
    EXPECT_FALSE(m_Controller.IsSceneChangeAwaitingAnswer()) << "this Save As opens the other scene";
}

// The dialog asks if the file goes, and does not know that it changed.
TEST_F(SceneSaveChangedSceneTests, ASaveAsOverTheOwnFileAsksBeforeItReplacesAChangedScene)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    m_Controller.RequestSaveSceneAs();
    ASSERT_NO_FATAL_FAILURE(EditorTesting::SaveInTheDialog(m_Root, m_House));
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_TRUE(HouseHas("Stove")) << "the dialog replaced the file of the other program";

    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_TRUE(HouseHas("Door")) << "Replace wrote nothing";
    EXPECT_FALSE(HouseHas("Stove"));
    EXPECT_FALSE(m_Controller.IsSceneDirty());
}

TEST_F(SceneSaveChangedSceneTests, AReplaceAsksAgainForASceneThatChangedDuringTheQuestion)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    m_Controller.RequestSaveScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Chair"));

    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_TRUE(HouseHas("Chair")) << "the answer was for the earlier file";
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_TRUE(HouseHas("Door"));
}

TEST_F(SceneSaveChangedSceneTests, ASaveOfAToolReplacesAChangedSceneOnlyWithForce)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    std::string error;
    EXPECT_FALSE(m_Controller.SaveActiveScene(&error));
    EXPECT_NE(error.find("force=true"), std::string::npos) << error;
    EXPECT_FALSE(m_Controller.SaveActiveSceneAs(m_House, &error)) << "the same save, with the path in the call";
    EXPECT_TRUE(HouseHas("Stove"));
    EXPECT_TRUE(m_Controller.SaveActiveScene(&error, Editor::DegradedSavePolicy::SaveAnyway)) << error;
    EXPECT_TRUE(HouseHas("Door"));
}

TEST_F(SceneSaveChangedSceneTests, ASaveBeforeAQuitReplacesNoChangedSceneAndSaysWhy)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    bool quits = false;
    m_Controller.PromptSaveBefore("quitting", [&quits](bool) { quits = true; }, {});
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_FALSE(quits) << "the changes are lost";
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
    EXPECT_TRUE(HouseHas("Stove"));
}

TEST_F(SceneSaveChangedSceneTests, ANoticeOffersSaveAsAndReloadForAChangedScene)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_NE(Notice().Text.find("House.scene"), std::string::npos) << Notice().Text;
    ASSERT_TRUE(Notice().First.OnInvoke);
    Notice().First.OnInvoke();
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));

    ASSERT_TRUE(Notice().Second.OnInvoke);
    Notice().Second.OnInvoke();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("confirm", nullptr));
    m_Controller.Update(nullptr);
    m_Controller.Update(nullptr);
    EXPECT_TRUE(Notice().Text.empty()) << "the notice stays after Reload";
    ASSERT_TRUE(Document().Save()) << Document().GetLastSaveFailure().value_or("");
    EXPECT_TRUE(HouseHas("Stove")) << "Reload did not open the changed file";
}

TEST_F(SceneSaveChangedSceneTests, TheNoticeOfAChangeInPlayShowsAfterPlay)
{
    bool playing = true;
    m_Controller.SetPlayModeProbe([&playing]() { return playing; });
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_TRUE(Notice().Text.empty()) << "a notice whose buttons do nothing in Play";

    playing = false;
    LookAtHouse();
    EXPECT_FALSE(Notice().Text.empty()) << "the report from Play is lost";
    m_Controller.SetPlayModeProbe({});
}

TEST_F(SceneSaveChangedSceneTests, TheNoticeShowsOnlyWhileTheSceneFileIsChanged)
{
    ASSERT_TRUE(Document().Save());
    ReportHouse();
    EXPECT_TRUE(Notice().Text.empty()) << "the save of the editor counts as a change";
    Document().MarkDirty();

    const std::string saved = ReadText(m_House);
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_FALSE(Notice().Text.empty());
    WriteHouse(saved);
    ReportHouse();
    EXPECT_TRUE(Notice().Text.empty()) << "the file has the saved text again";

    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_FALSE(Notice().Text.empty());
    ASSERT_TRUE(Document().SaveAs(m_House.parent_path() / "Mine.scene"));
    m_Controller.Update(nullptr);
    EXPECT_TRUE(Notice().Text.empty()) << "the open scene has a file of its own";
}

TEST_F(SceneSaveChangedSceneTests, TheNoticeNamesASceneFileThatMovesByItsNewName)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    const fs::path barn = m_House.parent_path() / "Barn.scene";
    fs::rename(m_House, barn);
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(m_House, barn));
    m_Controller.Update(nullptr);
    EXPECT_NE(Notice().Text.find("Barn.scene"), std::string::npos) << Notice().Text;
}

// The file can have a new name that the editor does not know yet, so a save that writes the old name asks first.
TEST_F(SceneSaveChangedSceneTests, ASceneFileThatIsGoneIsNamedInTheTitleAndASaveAsks)
{
    const std::string saved = ReadText(m_House);
    fs::remove(m_House);
    ReportHouse();
    EXPECT_NE(Notice().Text.find("deleted or moved"), std::string::npos) << Notice().Text;
    EXPECT_TRUE(Notice().Second.Label.empty()) << "there is no file to open";
    EXPECT_EQ(m_Controller.GetActiveSceneDisplayName(), std::optional<std::string>("House.scene (FILE MISSING)"));

    m_Controller.RequestSaveScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_NE(QuestionText().find("Write Again"), std::string::npos) << QuestionText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    std::string error;
    EXPECT_FALSE(m_Controller.SaveActiveScene(&error));
    EXPECT_NE(error.find("force=true to write it again"), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(m_House));

    WriteHouse(saved);
    ReportHouse();
    EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
    EXPECT_EQ(m_Controller.GetActiveSceneDisplayName(), std::optional<std::string>("House.scene"));

    fs::remove(m_House);
    m_Controller.RequestSaveScene();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_TRUE(HouseHas("Door")) << "Write Again wrote nothing";
}

TEST_F(SceneSaveChangedSceneTests, ASceneFileThatIsStillWrittenIsNoChangeYet)
{
    const std::string saved = ReadText(m_House);
    WriteHouse(saved.substr(0, saved.size() / 2));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetModified(assets.GetRegistry().GetAssetGUID(m_House), AssetType::Scene, m_House));
    m_Controller.Update(nullptr);
    ReadHouseAgain();
    EXPECT_TRUE(Notice().Text.empty()) << "a half of the file counts as the new version";
    WriteHouse(saved);
    ReadHouseAgain();
    ReadHouseAgain();
    EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
}

TEST_F(SceneSaveChangedSceneTests, ASceneFileThatDoesNotReadCountsAsChanged)
{
    const std::string saved = ReadText(m_House);
    PutAFolderInPlaceOfHouse();
    EXPECT_FALSE(Document().Save());
    ASSERT_TRUE(Document().GetLastSaveFailure().has_value());
    EXPECT_NE(Document().GetLastSaveFailure()->find("does not read now"), std::string::npos)
        << *Document().GetLastSaveFailure();

    // A lock of a moment is no news, and the notice of a longer one ends by itself. A busy computer can use up the
    // second of the first look.
    const auto reported = std::chrono::steady_clock::now();
    ReportHouse();
    if (std::chrono::steady_clock::now() - reported < std::chrono::milliseconds(900))
        EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
    const auto end = reported + std::chrono::seconds(20);
    while (Notice().Text.empty() && std::chrono::steady_clock::now() < end)
        ReadHouseAgain();
    EXPECT_NE(Notice().Text.find("does not read now"), std::string::npos) << Notice().Text;
    EXPECT_TRUE(Notice().Second.Label.empty()) << "a Reload can only fail now";
    WriteHouse(saved);
    while (!Notice().Text.empty() && std::chrono::steady_clock::now() < end)
        ReadHouseAgain();
    EXPECT_TRUE(Notice().Text.empty()) << "the file reads again and did not change";
    EXPECT_TRUE(Document().Save()) << Document().GetLastSaveFailure().value_or("");
}

// The scene file did not read when its backup was opened, so nobody knows what it held then. A save that cannot read it
// again does not take it for the same file.
TEST_F(SceneSaveChangedSceneTests, ASceneFileThatDidNotReadAtTheOpenCountsAsChanged)
{
    const fs::path backup = m_Folder.Path() / "Backup.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, backup, {.backupOf = "House.scene"}));
    PutAFolderInPlaceOfHouse();
    ASSERT_TRUE(Document().OpenSceneRecovered(backup, m_House));
    EXPECT_FALSE(Document().Save());
    ASSERT_TRUE(Document().GetLastSaveFailure().has_value());
    EXPECT_NE(Document().GetLastSaveFailure()->find("does not read now"), std::string::npos)
        << *Document().GetLastSaveFailure();
}

// The world of the editor does not have the run state of a game, so a save over the file would lose it for the player.
TEST_F(SceneSaveChangedSceneTests, NoSaveReplacesASavedGame)
{
    const std::string saved = SaveAGame(m_Slot, 240);
    const fs::path backup = m_Folder.Path() / "Backup.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, backup, {.backupOf = "Slot1.scene"}));
    const auto expectRefused = [&](bool hasSaved, const char* how, const char* words = kMakeAScene)
    {
        SCOPED_TRACE(how);
        EXPECT_FALSE(hasSaved);
        EXPECT_NE(Document().GetLastSaveFailure().value_or("").find(words), std::string::npos)
            << Document().GetLastSaveFailure().value_or("no word");
        EXPECT_TRUE(Document().IsDirty());
        EXPECT_EQ(ReadText(m_Slot), saved);
    };
    expectRefused(Document().SaveAs(m_Slot), "Save As of another scene", kChooseAnotherName);
    EXPECT_EQ(Document().GetScenePath(), m_House);
    for (const fs::path& content : {fs::path(), backup})
    {
        ASSERT_NO_FATAL_FAILURE(OpenTheSavedGame(content));
        expectRefused(Document().Save(), content.empty() ? "opened" : "restored");
        expectRefused(Document().Save(Editor::DegradedSavePolicy::SaveAnyway), "with force");
    }
}

TEST_F(SceneSaveChangedSceneTests, ASaveAsMakesASceneOfASavedGame)
{
    const std::string saved = SaveAGame(m_Slot, 240);
    ASSERT_NO_FATAL_FAILURE(OpenTheSavedGame());
    ASSERT_TRUE(Document().SaveAs(m_House, Editor::DegradedSavePolicy::SaveAnyway))
        << Document().GetLastSaveFailure().value_or("");
    EXPECT_EQ(ReadText(m_Slot), saved);
    EXPECT_TRUE(HouseHas("Hero") && HouseHas("Door")) << ReadText(m_House);
    EXPECT_EQ(ReadText(m_House).find("simulation_tick"), std::string::npos);
    Add("Window");
    EXPECT_TRUE(Document().Save()) << "the next save goes to the scene";
}

// The graphics device is lost while a saved game is open. No Save As can come, so the save makes the scene itself, in
// the project.
TEST_F(SceneSaveChangedSceneTests, ASaveWithoutAScreenMakesASceneOfASavedGame)
{
    const std::string saved = SaveAGame(m_Slot, 240);
    ASSERT_NO_FATAL_FAILURE(OpenTheSavedGame());
    const std::string text = m_Controller.SaveAllWithoutAScreen({});
    const fs::path scene = m_Project / "Assets" / "Slot1 (Recovered).scene";
    EXPECT_NE(text.find("'Slot1.scene' is a saved game"), std::string::npos) << text;
    const std::string written = ReadText(scene);
    for (const char* object : {"\"Hero\"", "\"Door\""})
        EXPECT_NE(written.find(object), std::string::npos) << written;
    EXPECT_EQ(Document().GetScenePath(), scene);
    EXPECT_FALSE(Document().IsDirty());
    EXPECT_EQ(ReadText(m_Slot), saved);
}

// The scene has a link whose id names no object. A save keeps the line, so no window asks before it.
TEST_F(SceneSaveChangedSceneTests, ASaveThatKeepsEachLineAsksNothing)
{
    std::ofstream(m_House, std::ios::binary | std::ios::app)
        << "\n[entity id=\"guard\"]\nName.value = \"Guard\"\nNavigationAgent.Surface = \"gone\"\n";
    const auto save = [this](bool byMenu)
    {
        std::string error;
        if (byMenu)
            m_Controller.RequestSaveScene();
        else
            EXPECT_TRUE(m_Controller.SaveActiveScene(&error, Editor::DegradedSavePolicy::Refuse)) << error;
    };
    for (const bool byMenu : {true, false})
    {
        SCOPED_TRACE(byMenu ? "the menu" : "a tool");
        ASSERT_TRUE(Document().OpenSceneReplace(m_House));
        while (Document().IsSceneBuildInProgress())
            Document().PumpSceneBuild(std::chrono::milliseconds(100));
        ASSERT_TRUE(Document().GetOutstandingLoadDegraded().has_value());
        Add(byMenu ? "Window" : "Chimney");
        save(byMenu);
        EXPECT_EQ(m_Controller.GetActiveModalKind(), "");
        EXPECT_FALSE(Document().IsDirty());
        EXPECT_TRUE(HouseHas(byMenu ? "Window" : "Chimney"));
        EXPECT_NE(ReadText(m_House).find("NavigationAgent.Surface = \"gone\""), std::string::npos) << ReadText(m_House);
    }
}

// The game saves again while the editor has its file open. Neither "Replace" nor force=true can settle that save, so
// nobody offers them.
TEST_F(SceneSaveChangedSceneTests, ASaveOverASavedGameSaysWhyAndAsksNothing)
{
    SaveAGame(m_Slot, 240);
    std::ofstream(m_Slot, std::ios::binary | std::ios::app) << "Name.noSuchField = 1\n";
    ASSERT_NO_FATAL_FAILURE(OpenTheSavedGame());
    ASSERT_GT(Document().CountLinesThatASaveLoses(), 0u);
    const std::string saved = SaveAGame(m_Slot, 300);

    m_Controller.RequestSaveScene();
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
    EXPECT_NE(Document().GetLastSaveFailure().value_or("").find(kMakeAScene), std::string::npos);
    ASSERT_TRUE(m_Controller.RespondToActiveModal("ok", nullptr));

    for (const auto policy : {Editor::DegradedSavePolicy::Refuse, Editor::DegradedSavePolicy::SaveAnyway})
    {
        std::string error;
        EXPECT_FALSE(m_Controller.SaveActiveScene(&error, policy));
        EXPECT_NE(error.find(kMakeAScene), std::string::npos) << error;
        EXPECT_EQ(error.find("force"), std::string::npos) << error;
        EXPECT_FALSE(m_Controller.SaveActiveSceneAs(m_Slot, &error, policy));
        EXPECT_NE(error.find(kMakeAScene), std::string::npos) << error;
        EXPECT_EQ(error.find("force"), std::string::npos) << error;
    }
    EXPECT_EQ(ReadText(m_Slot), saved);
}

TEST_F(SceneSaveChangedSceneTests, ASavedGameStopsTheQuitAndTheSceneChangeThatWaitForItsSave)
{
    const std::string saved = SaveAGame(m_Slot, 240);
    ASSERT_NO_FATAL_FAILURE(OpenTheSavedGame());
    bool quits = false;
    m_Controller.PromptSaveBefore("quitting", [&quits](bool) { quits = true; }, {});
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_FALSE(quits) << "the changes are lost";
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "notice");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("ok", nullptr));

    ASSERT_TRUE(m_Controller.RequestOpenScene(m_House, /*additive=*/false));
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
    m_Controller.Update(nullptr);
    EXPECT_EQ(Document().GetScenePath(), m_Slot) << "the other scene opened";
    EXPECT_TRUE(Document().IsDirty());
    EXPECT_EQ(ReadText(m_Slot), saved);
}

// Changes `scene` when there is one, else a document of another panel.
class StepWithoutEffect final : public Editor::IEditorCommand
{
public:
    explicit StepWithoutEffect(Editor::SceneDocumentManager* scene) : m_Scene(scene) {}
    const char* GetName() const override { return "Step"; }
    void Do() override { Undo(); }
    void Undo() override
    {
        if (m_Scene)
            m_Scene->MarkDirty();
    }

private:
    Editor::SceneDocumentManager* m_Scene;
};

template <typename T>
T* AddTo(UIElement& parent, std::unique_ptr<T> child)
{
    T* added = child.get();
    parent.AddChild(std::move(child));
    return added;
}

class OpenMenu final : public UIElement, public DismissablePopup
{
public:
    OpenMenu() : DismissablePopup(this) {}
    bool IsPopupOpen() const override { return m_Open; }
    void DismissPopup() override { m_Open = false; }

protected:
    void OnOwnerManagerChanged(UIManager* owner) override { UpdatePopupRegistration(owner); }

private:
    bool m_Open = true;
};

// The target of a drag that wrote no preview yet.
Editor::UndoRedoService::SnapshotTarget TargetWithoutEffect()
{
    using Snapshot = Editor::UndoRedoService::SnapshotTarget::Snapshot;
    return {0, [](const int&, Snapshot&) { return true; }, [](const int&, const Snapshot&) { return true; }};
}

// Every change is saved, so the changed file opens by itself.
class SceneReloadTests : public SceneSaveChangedSceneTests
{
protected:
    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(SceneSaveChangedSceneTests::SetUp());
        Editor::GivePlacesToNewRows(m_World); // the editor does it once per frame, so before a save
        m_History.Execute(std::make_unique<StepWithoutEffect>(&Document()));
        ASSERT_TRUE(Document().Save()) << Document().GetLastSaveFailure().value_or("");
        ReportHouse();
        Reloaded() = {};
    }

    void TearDown() override
    {
        m_Controller.SetPlayModeProbe({});
        m_Controller.SetForEachWindowUi({});
        Reloaded() = {};
        SceneSaveChangedSceneTests::TearDown();
    }

    static Editor::TestStubs::RecordedStandingNotice& Reloaded() { return Editor::TestStubs::ReloadedSceneNotice(); }

    // Reads the file again until `done`, for the waits that need more than one look.
    void UpdateUntil(const std::function<bool()>& done)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done() && std::chrono::steady_clock::now() < end)
            ReadHouseAgain();
    }

    // The scene file of another program, which places one instance of the prefab `crate`.
    void WriteHouseWithCrate(const fs::path& crate)
    {
        WriteHouse(std::format("[scene name=\"House\" version=1]\n[resource id=\"crate\" path=\"{}\"]\n"
                               "[prefab id=\"crate\" source=\"crate\"]\n",
                               PathToUtf8(crate)));
    }

    // The same with the subscene `yard`.
    void WriteHouseWithYard(const fs::path& yard)
    {
        WriteHouse(std::format("[scene name=\"House\" version=1]\n[resource id=\"yard\" path=\"{}\"]\n"
                               "[subscene id=\"yard\" source=\"yard\"]\n",
                               PathToUtf8(yard)));
    }

    void ReloadThroughTheNotice()
    {
        ASSERT_TRUE(Notice().Second.OnInvoke);
        Notice().Second.OnInvoke();
        ASSERT_TRUE(m_Controller.RespondToActiveModal("confirm", nullptr));
        m_Controller.Update(nullptr);
        m_Controller.Update(nullptr);
    }

    // The file of the prefab `crate` comes, and the file watcher reports it.
    void BringCrate(const fs::path& crate)
    {
        fs::create_directories(crate.parent_path());
        std::ofstream(crate, std::ios::binary) << "[prefab version=1]\n[entity id=\"root\"]\n";
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        assets.GetEventDispatcher().DispatchEvent(
            AssetEvents::AssetCreated(assets.GetRegistry().GetOrCreateAssetGUID(crate), AssetType::Prefab, crate));
        LookAtHouse();
        m_Controller.Update(nullptr);
    }

    // Writes into the world as a system does: no edit reports it.
    void MoveAll(double x)
    {
        m_World.Query<ECS::Write<Components::Transform>>().Each([x](Components::Transform& transform)
                                                                { transform.Position.X = x; });
    }

    Editor::EditorChangeNotifications::WorldStructureChangedEvent PlayEnded()
    {
        Editor::EditorChangeNotifications::WorldStructureChangedEvent ended{};
        ended.world = &m_World;
        ended.change = Editor::EditorChangeNotifications::StructureChange::PlayEnded;
        return ended;
    }

    bool HasObject(const std::string& name)
    {
        bool found = false;
        m_World.Query<ECS::Read<Components::Name>>().Each([&](const Components::Name& one)
                                                          { found = found || one.View() == name; });
        return found;
    }

    // The world holds the objects of the file: Lamp, Door and each one that another program added.
    static constexpr size_t kSaved = 2;
    static constexpr size_t kWithStove = 3;

    const fs::path m_Recovered = m_House.parent_path() / "House (Recovered).scene";
};

TEST_F(SceneReloadTests, ASceneWithNoUnsavedChangeLoadsAgain)
{
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove);
    EXPECT_FALSE(m_Controller.IsSceneDirty());
    EXPECT_FALSE(m_History.CanUndo()) << "the step belongs to the world from before the reload";
    EXPECT_TRUE(Notice().Text.empty());
    EXPECT_NE(Reloaded().Text.find("\"House.scene\" was loaded again"), std::string::npos) << Reloaded().Text;
    EXPECT_NE(Reloaded().Text.find("undo history starts again"), std::string::npos) << Reloaded().Text;
}

TEST_F(SceneReloadTests, TheReloadKeepsTheCameraAndTheHierarchyOfTheEditor)
{
    Scene::SceneEditorCamera camera;
    camera.YawDeg = 33.0f;
    m_Controller.SetEditorCameraCapture([camera]() { return camera; });
    m_Controller.SetHierarchyUiCaptureForSave(
        []()
        {
            Scene::SceneHierarchyUi rows;
            rows.selectionSceneEntityTagsOrdered = {"Selected"};
            return rows;
        });
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    const auto takenCamera = m_Controller.ConsumeEditorCameraFromLastDocumentLoad();
    ASSERT_TRUE(takenCamera && takenCamera->Camera) << "the camera of the file replaces that of the editor";
    EXPECT_EQ(takenCamera->Camera->YawDeg, 33.0f);
    const auto rows = m_Controller.ConsumeHierarchyUiFromLastDocumentLoad();
    ASSERT_TRUE(rows && rows->Ui);
    EXPECT_EQ(rows->Ui->selectionSceneEntityTagsOrdered, std::vector<std::string>{"Selected"});
}

TEST_F(SceneReloadTests, TheReloadWaitsForTheEndOfPlayAndOfADialog)
{
    bool playing = true;
    m_Controller.SetPlayModeProbe([&playing]() { return playing; });
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload replaced the world in Play";

    playing = false;
    m_Controller.RequestSaveSceneAs();
    LookAtHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload replaced the scene that a dialog asks about";

    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << "the reload did not come after the dialog";
}

TEST_F(SceneReloadTests, TheReloadWaitsForTheEndOfABrushStrokeAndOfADrag)
{
    Editor::HeldGesture stroke = m_History.OpenHeldGesture([]() {});
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload replaced the world under the brush";
    m_History.EndHeldGesture();

    auto drag = m_History.BeginInteractiveEdit("Drag", TargetWithoutEffect());
    ASSERT_TRUE(static_cast<bool>(drag));
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload replaced the world under the drag";
    drag.Cancel();
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << "the reload did not come after the drag";
}

TEST_F(SceneReloadTests, AFileThatIsBackBeforeTheReloadKeepsTheUndoHistory)
{
    const std::string saved = ReadText(m_House);
    Editor::HeldGesture stroke = m_History.OpenHeldGesture([]() {});
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    WriteHouse(saved);
    m_History.EndHeldGesture();
    m_Controller.Update(nullptr);
    EXPECT_TRUE(m_History.CanUndo()) << "the scene loaded again for a file that did not change";
    EXPECT_TRUE(Reloaded().Text.empty()) << Reloaded().Text;
}

TEST_F(SceneReloadTests, AFileThatDoesNotReadOrEndsInTheMiddleLeavesTheSceneOpen)
{
    const std::string saved = ReadText(m_House);
    PutAFolderInPlaceOfHouse();
    ReportHouse();
    UpdateUntil([]() { return !Notice().Text.empty(); });
    EXPECT_NE(Notice().Text.find("does not read now"), std::string::npos) << Notice().Text;
    EXPECT_EQ(m_World.GetEntityCount(), kSaved);
    EXPECT_TRUE(m_History.CanUndo());

    WriteHouse(saved + "\n[entity id=\"Stove");
    ReportHouse();
    UpdateUntil([]() { return Notice().Text.find("ends in the middle") != std::string::npos; });
    EXPECT_NE(Notice().Text.find("ends in the middle"), std::string::npos) << Notice().Text;
    EXPECT_EQ(m_World.GetEntityCount(), kSaved);
    EXPECT_TRUE(m_History.CanUndo());

    WriteHouse(saved);
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    UpdateUntil([this]() { return m_World.GetEntityCount() == kWithStove; });
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << "the whole file does not load";
}

// The open scene can be all that is left of it, and there is no file to load.
TEST_F(SceneReloadTests, ASceneFileThatIsGoneLeavesTheSceneOpen)
{
    ASSERT_TRUE(fs::remove(m_House));
    ReportHouse();
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kSaved);
    EXPECT_EQ(Document().GetScenePath(), m_House);
    EXPECT_FALSE(Document().GetLastLoadFailure()) << "the editor tried to load a file that is gone";
    EXPECT_TRUE(Reloaded().Text.empty()) << Reloaded().Text;

    ASSERT_TRUE(Document().Save(Editor::DegradedSavePolicy::SaveAnyway));
    EXPECT_TRUE(HouseHas("Lamp"));
}

// A pull can rename the open scene and put another one at its path. Each has its own unsaved past, so the notice asks.
TEST_F(SceneReloadTests, AnotherSceneAtThePathLeavesTheSceneOpen)
{
    const auto bring = [this](const char* scene, const char* object)
    {
        WriteHouse(std::format("[scene name=\"{}\" version=1]\n[entity id=\"{}\"]\nName.value = \"{}\"\n", scene, object,
                               object));
        ReportHouse();
        m_Controller.Update(nullptr);
    };
    bring("Barn", "Hay");
    EXPECT_TRUE(HasObject("Lamp")) << "another scene replaced the open one";
    EXPECT_TRUE(Reloaded().Text.empty()) << Reloaded().Text;
    EXPECT_NE(Notice().Text.find("another scene"), std::string::npos) << Notice().Text;

    bring("House", "Stove");
    EXPECT_TRUE(HasObject("Stove")) << "the next version of the open scene did not load";
    EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
}

// With unsaved work a Reload costs that work, so the notice says also then what the file is.
TEST_F(SceneSaveChangedSceneTests, TheNoticeSaysThatTheChangedFileEndsInTheMiddle)
{
    WriteHouse(ReadText(m_House) + "\n[entity id=\"Stove");
    ReportHouse();
    EXPECT_NE(Notice().Text.find("ends in the middle"), std::string::npos) << Notice().Text;
    WriteHouse(ReadText(m_House) + "\"]\n");
    ReportHouse();
    EXPECT_FALSE(Notice().Text.empty()) << "control: the file is still a changed one";
    EXPECT_EQ(Notice().Text.find("ends in the middle"), std::string::npos) << Notice().Text;
}

TEST_F(SceneReloadTests, AFileThatDoesNotLoadLeavesTheSceneOpenUntilItIsRepaired)
{
    const std::string saved = ReadText(m_House);
    // A merge that took the object of both sides: the id is there twice.
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kSaved);
    EXPECT_NE(Notice().Text.find("does not load"), std::string::npos) << Notice().Text;
    EXPECT_EQ(Notice().Text.find("Reload loads"), std::string::npos) << "Reload fails too: " << Notice().Text;

    WriteHouse(saved);
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << "the repaired file did not load";
    EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
}

// Version control writes the files in the order of their paths, so a scene can come before a prefab that it names.
TEST_F(SceneReloadTests, ASceneThatComesBeforeItsPrefabLoadsWhenThePrefabComes)
{
    const fs::path crate = m_House.parent_path() / "Props" / "Crate.prefab";
    WriteHouseWithCrate(crate);
    ReportHouse();
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_World.GetEntityCount(), kSaved);
    ASSERT_NE(Notice().Text.find("does not load"), std::string::npos) << Notice().Text;

    BringCrate(crate);
    EXPECT_EQ(m_World.GetEntityCount(), 1u) << "the scene did not load after its prefab came";
    EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
}

// The person began to work before the prefab came, so the scene does not load. The notice must not say that the prefab
// is missing any more.
TEST_F(SceneReloadTests, TheNoticeForgetsAMissingFileThatCame)
{
    const fs::path crate = m_House.parent_path() / "Props" / "Crate.prefab";
    WriteHouseWithCrate(crate);
    ReportHouse();
    m_Controller.Update(nullptr);
    ASSERT_NE(Notice().Text.find("Crate.prefab"), std::string::npos) << Notice().Text;
    Add("Work since then");

    BringCrate(crate);
    EXPECT_EQ(m_World.GetEntityCount(), kSaved + 1) << "the reload took the work of the person";
    EXPECT_FALSE(Notice().Text.empty());
    EXPECT_EQ(Notice().Text.find("Crate.prefab"), std::string::npos) << Notice().Text;
}

// A subscene is a file of its own. Without it the new version has no objects of it.
TEST_F(SceneReloadTests, ASceneThatComesBeforeItsSubsceneLoadsWhenTheSubsceneComes)
{
    const fs::path yard = m_House.parent_path() / "Yard.scene";
    WriteHouseWithYard(yard);
    ReportHouse();
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_World.GetEntityCount(), kSaved);
    ASSERT_NE(Notice().Text.find("does not load"), std::string::npos) << Notice().Text;

    std::ofstream(yard, std::ios::binary) << "[scene name=\"Yard\" version=1]\n[entity id=\"tree\"]\n";
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetCreated(assets.GetRegistry().GetOrCreateAssetGUID(yard), AssetType::Scene, yard));
    LookAtHouse();
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), 2u) << "the scene did not load after its subscene came";
    EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
}

// The file is deleted for good, or its path has a typing error. The notice names it, and the person can go on without it.
TEST_F(SceneReloadTests, AReloadTakesASceneWhoseSubsceneNeverComes)
{
    WriteHouseWithYard(m_House.parent_path() / "Yard.scene");
    ReportHouse();
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_World.GetEntityCount(), kSaved);
    EXPECT_NE(Notice().Text.find("Yard.scene"), std::string::npos) << Notice().Text;
    EXPECT_NE(Notice().Text.find("Reload loads it now"), std::string::npos) << Notice().Text;
    ReloadThroughTheNotice();
    EXPECT_EQ(m_World.GetEntityCount(), 1u) << "the subscene has its root alone";
    EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
}

TEST_F(SceneReloadTests, AReloadTakesASceneWhosePrefabNeverComes)
{
    WriteHouseWithCrate(m_House.parent_path() / "Props" / "Crate.prefab");
    ReportHouse();
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_World.GetEntityCount(), kSaved);
    EXPECT_NE(Notice().Text.find("Crate.prefab"), std::string::npos) << Notice().Text;
    EXPECT_NE(Notice().Text.find("Reload loads it now"), std::string::npos) << Notice().Text;
    ReloadThroughTheNotice();
    EXPECT_EQ(m_World.GetEntityCount(), 1u) << "the instance has its root alone";
    EXPECT_TRUE(Notice().Text.empty()) << Notice().Text;
}

// A write that no edit reports is found at the last look before the world goes. The notice asks, and the log names the
// object. The scene does not count as unsaved, because nobody changed it. After a save the reload comes by itself again.
TEST_F(SceneReloadTests, AWriteThatNobodyReportedKeepsTheSceneOpen)
{
    MoveAll(77.0);
    ASSERT_FALSE(m_Controller.IsSceneDirty());
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ReportHouse();
    }
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload took the move";
    EXPECT_FALSE(m_Controller.IsSceneDirty());
    EXPECT_NE(Notice().Text.find("a change that no edit made"), std::string::npos) << Notice().Text;
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "[entity id=\"lamp\"]"), 1u) << "no line names the object, or each frame does";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Transform.position"), 1u) << "no line names the field";

    ASSERT_TRUE(Document().Save(Editor::DegradedSavePolicy::SaveAnyway));
    ASSERT_NE(ReadText(m_House).find("77"), std::string::npos) << "the move is lost";
    ReportHouse();
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove);
}

// Play writes into the open world, and Stop puts the scene back. That is no work of the person. A write from before Play
// that nobody reported still counts after it.
TEST_F(SceneReloadTests, TheReloadComesAlsoAfterPlay)
{
    const auto playAndStop = [this]
    {
        const Editor::SceneWorldSnapshot before = Document().CaptureWorldSnapshot();
        MoveAll(5.0);
        ASSERT_TRUE(Document().ApplyWorldSnapshot(before));
        MoveAll(6.0); // a step of Stop after the restore
        m_Notifications.NotifyWorldStructureChanged(PlayEnded());
    };
    ASSERT_NO_FATAL_FAILURE(playAndStop());
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove);

    MoveAll(77.0);
    const Editor::SceneWorldSnapshot before = Document().CaptureWorldSnapshot();
    ASSERT_TRUE(Document().ApplyWorldSnapshot(before));
    m_Notifications.NotifyWorldStructureChanged(PlayEnded());
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Bench"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << "the reload took the move from before Play";
    EXPECT_FALSE(Notice().Text.empty());
}

// The systems prepare the objects in the first frames after a load. That is no change of the scene, but a later write is one,
// and so is a write while a person drags.
TEST_F(SceneReloadTests, OnlyTheWritesOfTheFirstFramesAfterALoadAreNoChange)
{
    const auto loadsAfter = [this](const char* object, const std::function<void()>& firstFrames)
    {
        const size_t count = m_World.GetEntityCount();
        AddByAnotherProgram(object);
        ReportHouse();
        EXPECT_EQ(m_World.GetEntityCount(), count + 1u) << object << ": " << Notice().Text;
        firstFrames();
    };
    loadsAfter("Stove", [this]() { MoveAll(1.0); m_Controller.Update(nullptr); MoveAll(2.0); m_Controller.Update(nullptr); });
    m_Controller.Update(nullptr);
    loadsAfter("Bench",
               [this]()
               {
                   auto drag = m_History.BeginInteractiveEdit("Drag", TargetWithoutEffect());
                   MoveAll(3.0);
                   m_Controller.Update(nullptr);
                   drag.Cancel();
               });
    const size_t dragged = m_World.GetEntityCount();
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Table"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), dragged) << "the reload took what the drag wrote";
    EXPECT_FALSE(m_Controller.IsSceneDirty());

    ASSERT_TRUE(Document().Save(Editor::DegradedSavePolicy::SaveAnyway));
    ReportHouse();
    loadsAfter("Chair", [this]() { for (int frame = 0; frame < 3; ++frame) m_Controller.Update(nullptr); });
    MoveAll(4.0);
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Shelf"));
    ReportHouse();
    EXPECT_FALSE(HasObject("Shelf")) << "the reload took a write from after the first frames";
}

// The text of a save decides and not the write itself.
TEST_F(SceneReloadTests, AWriteThatIsPutBackIsNoChange)
{
    MoveAll(77.0);
    MoveAll(0.0);
    ASSERT_FALSE(Document().CaptureWorldSnapshot().HoldsFileContent) << "no write, so this test proves nothing";
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << Notice().Text;
}

// A sky turns its sun light in each frame that changes the light, and a save leaves these fields out. A sky whose time runs
// changes a field that a save writes.
TEST_F(SceneReloadTests, ASkyThatDrivesItsSunLoadsAgainAndASkyWhoseTimeRunsAsks)
{
    const ECS::EntityHandle sun = m_World.CreateEntity();
    m_World.AddComponentImmediate(sun, Components::MakeName("Sun"));
    m_World.AddComponentImmediate(sun, Components::Transform{});
    m_World.AddComponentImmediate(sun, Components::Light{.Type = Components::LightType::Directional});
    const ECS::EntityHandle sky = m_World.CreateEntity();
    m_World.AddComponentImmediate(sky, Components::MakeName("Sky"));
    m_World.AddComponentImmediate(sky, Components::SkyEnvironment{.SunLight = sun});
    ASSERT_TRUE(Document().Save()) << Document().GetLastSaveFailure().value_or("");
    ReportHouse();
    Engine::Renderer::RenderServices render;
    Engine::Renderer::SkyEnvironmentSystem system{&render};
    const auto loadsAfterAFrameOf = [&](const char* object, float32 seconds)
    {
        const size_t count = m_World.GetEntityCount();
        system.Update(m_World, seconds);
        EXPECT_FALSE(Document().CaptureWorldSnapshot().HoldsFileContent) << "the sky wrote nothing";
        AddByAnotherProgram(object);
        ReportHouse();
        return m_World.GetEntityCount() == count + 1u;
    };
    EXPECT_TRUE(loadsAfterAFrameOf("Stove", 0.0f)) << "after a save: " << Notice().Text;
    // The other program wrote no order of the objects, so the scene gets a file in the form of a save.
    ASSERT_TRUE(Document().Save(Editor::DegradedSavePolicy::SaveAnyway)) << Document().GetLastSaveFailure().value_or("");
    ASSERT_TRUE(Document().OpenSceneReplace(m_House));
    ReportHouse();
    for (int frame = 0; frame < 3; ++frame)
        m_Controller.Update(nullptr);
    EXPECT_TRUE(loadsAfterAFrameOf("Bench", 0.0f)) << "after a load: " << Notice().Text;

    m_World.Query<ECS::Write<Components::SkyEnvironment>>().Each([](Components::SkyEnvironment& open)
                                                                 { open.AnimateTimeOfDay = true; });
    ASSERT_TRUE(Document().Save(Editor::DegradedSavePolicy::SaveAnyway)) << Document().GetLastSaveFailure().value_or("");
    ReportHouse();
    EXPECT_FALSE(loadsAfterAFrameOf("Table", 1.0f)) << "the reload took the hour of the sky";
    EXPECT_FALSE(m_Controller.IsSceneDirty());
    EXPECT_FALSE(Notice().Text.empty());
}

// A changed prefab file writes into the open scene. That is no edit of the scene.
TEST_F(SceneReloadTests, AChangedPrefabFileDoesNotKeepTheSceneOpen)
{
    const fs::path crate = m_House.parent_path() / "Props" / "Crate.prefab";
    fs::create_directories(crate.parent_path());
    const std::string root = "[prefab version=1]\n[entity id=\"root\"]\n";
    std::ofstream(crate, std::ios::binary) << root;
    const GUID prefab = EngineCore::GetInstance().GetAssetManager().GetRegistry().GetOrCreateAssetGUID(crate);
    WriteHouse(std::format("[scene name=\"House\" version=1]\n[resource id=\"crate\" path=\"{}\"]\n"
                           "[prefab id=\"crate\" source=\"crate\"]\n",
                           PathToUtf8(crate)));
    ReportHouse();
    ASSERT_EQ(m_World.GetEntityCount(), 1u) << Notice().Text;

    std::ofstream(crate, std::ios::binary | std::ios::trunc) << root << "[entity id=\"lid\" parent=\"root\"]\n";
    Scene::RebuildPrefab(prefab);
    ASSERT_EQ(m_World.GetEntityCount(), 2u) << "the instance did not change, so this test proves nothing";
    ASSERT_FALSE(m_Controller.IsSceneDirty());
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), 3u);
}

// A reload clears the undo history, so it comes by itself only for steps that are in the saved scene.
TEST_F(SceneReloadTests, AStepOfAnotherPanelOrAnUndoneStepKeepsTheSceneOpenAlsoAfterPlay)
{
    m_History.Execute(std::make_unique<StepWithoutEffect>(nullptr));
    ASSERT_FALSE(m_Controller.IsSceneDirty());
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_FALSE(Notice().Text.empty());
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload took the step of another panel";
    m_Controller.RequestRevertScene();
    const auto* question =
        dynamic_cast<const Label*>(m_Root.GetChildren().back()->FindById("confirm-action-message"_sid));
    ASSERT_NE(question, nullptr);
    EXPECT_NE(question->GetText().find("steps of other panels"), std::string::npos) << question->GetText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));

    // The drop of a texture is a step of the scene, and it also keeps what the material file had before.
    EXPECT_TRUE(
        Editor::TextureDropOnMeshCommand("Drop", nullptr, {}, {}, {}, {}, {}, nullptr).HoldsFileContent());

    m_History.Clear();
    m_History.Execute(std::make_unique<StepWithoutEffect>(&Document()));
    m_History.Undo();
    ASSERT_FALSE(m_Controller.IsSceneDirty());
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_FALSE(Notice().Text.empty());

    bool playing = true;
    m_Controller.SetPlayModeProbe([&playing]() { return playing; });
    m_Controller.Update(nullptr);
    playing = false;
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload took the undone step";
    EXPECT_TRUE(m_History.CanRedo());
    EXPECT_FALSE(Notice().Text.empty());
}

TEST_F(SceneReloadTests, TypedTextThatIsNotEnteredKeepsTheSceneOpen)
{
    UIManager window{nullptr};
    window.SetRoot(std::make_unique<UIElement>("Window"));
    auto field = std::make_unique<TextField>();
    TextField* name = field.get();
    window.GetRootElement()->AddChild(std::move(field));
    window.FocusElement(name);
    m_Controller.SetForEachWindowUi([&window](const std::function<void(const UIManager&)>& visit) { visit(window); });

    window.OnChar('X');
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload dropped the typed text";
    EXPECT_FALSE(Notice().Text.empty());

    window.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0);
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << "nothing is unsaved after Escape";
    m_Controller.SetForEachWindowUi({});
}

// A comment waits in the Inspector until it is sent, also without the focus. A script has a document of its own.
TEST_F(SceneReloadTests, ATextThatWaitsInTheInspectorKeepsTheSceneOpen)
{
    UIManager window{nullptr};
    window.SetRoot(std::make_unique<UIElement>("Window"));
    UIElement* inspector = AddTo(*window.GetRootElement(), std::make_unique<UIElement>("Inspector"));
    inspector->AddClass("inspector-panel");
    TextArea* comment = AddTo(*inspector, std::make_unique<TextArea>());
    TextArea* script = AddTo(*window.GetRootElement(), std::make_unique<TextArea>());
    comment->SetOnSubmit([comment]() { comment->SetValue({}); });
    m_Controller.SetForEachWindowUi([&window](const std::function<void(const UIManager&)>& visit) { visit(window); });

    window.FocusElement(comment);
    window.OnChar('X');
    window.FocusElement(script);
    window.OnChar('Y');
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload dropped the comment";
    EXPECT_FALSE(Notice().Text.empty());

    window.FocusElement(comment);
    window.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0);
    window.FocusElement(script);
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << "only the script has typed text now";
}

TEST_F(SceneReloadTests, TheReloadWaitsForTheEndOfAnOpenMenu)
{
    UIManager window{nullptr};
    window.SetRoot(std::make_unique<UIElement>("Window"));
    OpenMenu* menu = AddTo(*window.GetRootElement(), std::make_unique<OpenMenu>());
    m_Controller.SetForEachWindowUi([&window](const std::function<void(const UIManager&)>& visit) { visit(window); });
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    EXPECT_EQ(m_World.GetEntityCount(), kSaved) << "the reload replaced the objects that the menu is about";

    menu->DismissPopup();
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_World.GetEntityCount(), kWithStove) << "the reload did not come after the menu";
}

TEST_F(SceneReloadTests, KeepEarlierVersionWritesTheVersionFromBeforeTheFirstReload)
{
    const std::string saved = ReadText(m_House);
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Chair"));
    ReportHouse();
    UpdateUntil([this]() { return m_World.GetEntityCount() == kWithStove + 1; });
    ASSERT_EQ(m_World.GetEntityCount(), kWithStove + 1);
    EXPECT_FALSE(fs::exists(m_Recovered)) << "a reload writes a file that nobody asked for";

    ASSERT_TRUE(Reloaded().Second.OnInvoke);
    const std::function<void()> keep = Reloaded().Second.OnInvoke;
    keep();
    EXPECT_EQ(ReadText(m_Recovered), saved);
    EXPECT_TRUE(HouseHas("Chair")) << "the file of the other program changed";
    EXPECT_EQ(m_Controller.GetActiveScenePath(), m_House);
    EXPECT_TRUE(Reloaded().Text.empty()) << "the notice stays after its answer";
}

TEST_F(SceneReloadTests, KeepEarlierVersionStandsBesideASceneWithANewName)
{
    const std::string saved = ReadText(m_House);
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    const fs::path cottage = m_House.parent_path() / "Cottage.scene";
    fs::rename(m_House, cottage);
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(m_House, cottage));
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_Controller.GetActiveScenePath(), cottage);

    ASSERT_TRUE(Reloaded().Second.OnInvoke);
    const std::function<void()> keep = Reloaded().Second.OnInvoke;
    keep();
    EXPECT_FALSE(fs::exists(m_House)) << "the old name is a scene again";
    EXPECT_EQ(ReadText(m_House.parent_path() / "Cottage (Recovered).scene"), saved);
}

TEST_F(SceneReloadTests, TheEarlierVersionGoesWithTheNextSaveAndWithAFileThatIsBack)
{
    const std::string saved = ReadText(m_House);
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    ASSERT_FALSE(Reloaded().Text.empty());
    UpdateUntil([this]() { return !Document().IsSceneBuildInProgress(); });
    ASSERT_TRUE(Document().Save()) << Document().GetLastSaveFailure().value_or("");
    m_Controller.Update(nullptr);
    EXPECT_TRUE(Reloaded().Text.empty()) << "the notice stays after a save";

    // A branch switch there and back.
    const std::string withStove = ReadText(m_House);
    WriteHouse(saved);
    ReportHouse();
    UpdateUntil([]() { return !Reloaded().Text.empty(); });
    ASSERT_FALSE(Reloaded().Text.empty());
    WriteHouse(withStove);
    ReportHouse();
    UpdateUntil([]() { return Reloaded().Text.empty(); });
    EXPECT_TRUE(Reloaded().Text.empty()) << "the earlier version is the one that is open";
}

TEST_F(SceneReloadTests, ALoadThatStopsAfterTheClearOffersTheEarlierVersion)
{
    const std::string saved = ReadText(m_House);
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    // The memory for objects ends in the load: this release runs after the count of the objects and before the clear.
    m_Controller.SetSceneScopedGeneratorRelease([this] { ECS::WorldTestAccess::SetEntityLimit(m_World, 1u); });
    ReportHouse();
    m_Controller.SetSceneScopedGeneratorRelease({});
    ECS::WorldTestAccess::SetEntityLimit(m_World, ECS::kMaxEntities);
    ASSERT_FALSE(m_Controller.GetActiveScenePath().has_value());
    ASSERT_TRUE(Reloaded().Second.OnInvoke) << "the version from before is lost";
    const std::function<void()> keep = Reloaded().Second.OnInvoke;
    keep();
    EXPECT_EQ(ReadText(m_Recovered), saved);
}

TEST_F(SceneReloadTests, TheCopyOfAnEarlierVersionHasTerrainOfItsOwnAndKnowsLaterGround)
{
    const fs::path hill = m_House.parent_path() / "Hill.tzone";
    std::ofstream(hill, std::ios::binary) << "ground";
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(hill));
    const std::string ground = registry.GetAssetGUID(hill).ToString();
    const Editor::SceneFileVersion earlier{
        std::format("[scene name=\"House\" version=1]\n[entity id=\"Hill\"]\nTerrainSculptZone.payload = \"{}\"\n", ground),
        fs::last_write_time(hill)};
    const auto namesGround = [&ground](const Editor::EarlierSceneCopy& copy)
    { return ReadText(copy.ScenePath).find(ground) != std::string::npos; };

    const Editor::EarlierSceneCopy whole = Editor::WriteEarlierSceneVersion(m_House, earlier);
    ASSERT_EQ(whole.ScenePath, m_Recovered);
    EXPECT_FALSE(namesGround(whole)) << "a save of the copy writes the terrain of the scene";
    EXPECT_FALSE(whole.HasLaterTerrain || whole.MissesTerrain);

    fs::last_write_time(hill, earlier.Time + std::chrono::seconds(2));
    EXPECT_TRUE(Editor::WriteEarlierSceneVersion(m_House, earlier).HasLaterTerrain);

    fs::remove(hill);
    const Editor::EarlierSceneCopy gone = Editor::WriteEarlierSceneVersion(m_House, earlier);
    EXPECT_TRUE(gone.MissesTerrain);
    EXPECT_FALSE(namesGround(gone)) << "a save of the copy writes the terrain of the scene when it is back";

    // The file watcher reported the deleted file, so the project does not list it.
    ASSERT_TRUE(registry.TryUnregisterAssetByPath(hill));
    const Editor::EarlierSceneCopy unlisted = Editor::WriteEarlierSceneVersion(m_House, earlier);
    EXPECT_TRUE(unlisted.MissesTerrain) << "nobody hears that the terrain is gone";
    EXPECT_FALSE(namesGround(unlisted)) << "a save of the copy writes the terrain of the scene when it is back";
}

TEST_F(SceneReloadTests, TheReloadKeepsTheBackupOfAnotherEditor)
{
    const fs::path backup = Editor::SceneBackupPathFor(m_House);
    fs::create_directories(backup.parent_path());
    ASSERT_TRUE(Editor::RecordSceneInBackupManifest(m_House, "another-editor", std::nullopt,
                                                    /*anotherSceneAtPath*/ false, std::nullopt));
    std::ofstream(backup, std::ios::binary) << "[scene name=\"House\" version=1]\n";
    ASSERT_NO_FATAL_FAILURE(AddByAnotherProgram("Stove"));
    ReportHouse();
    ASSERT_EQ(m_World.GetEntityCount(), kWithStove);
    EXPECT_TRUE(fs::exists(backup)) << "the unsaved changes of the other editor have no backup now";
}
} // namespace
