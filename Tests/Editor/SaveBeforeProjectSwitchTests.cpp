// Opening another project from the picker asks to save a dirty scene first: Cancel keeps the
// current project, and Don't Save switches without asking again when the project's startup scene
// replaces the discarded one.

#include "Editor/Settings/SettingsStore.h"
#include "EditorChangeNotifications.h"
#include "LogCapture.h"
#include "NewerAssetTable.h"
#include "Panels/SaveSceneAsModal.h"
#include "Panels/SaveSceneChangesModal.h"
#include "PlayMode/PlayModeManager.h"
#include "Prefabs/PrefabService.h"
#include "Projects/ProjectStartupScene.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedAccessDenied.h"
#include "ScopedProjectSource.h"
#include "TestTempDir.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Build/GameConfig.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "Platform/UnfinishedCopyMarker.h"
#include "Types/PathUtils.h"
#include "Types/StringHash.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/MarkdownText.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;

class SaveBeforeProjectSwitchTests : public ::testing::Test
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
        m_Controller.AttachToRoot(m_Root, m_World, m_Notifications, nullptr);
        m_World.CreateEntity();
        m_Controller.MarkSceneDirty();
        ASSERT_TRUE(m_Controller.IsSceneDirty());
    }

    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    UIElement m_Root{"TestRoot"};
    Editor::SceneEditorController m_Controller;
};
} // namespace

TEST_F(SaveBeforeProjectSwitchTests, CancelKeepsTheCurrentProject)
{
    int switches = 0;
    int cancels = 0;
    m_Controller.PromptSaveBefore("opening another project", [&switches](bool) { ++switches; },
                                  [&cancels]() { ++cancels; });
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", &error)) << error;
    m_Controller.Update(nullptr);
    EXPECT_EQ(switches, 0) << "Cancel switched the project";
    EXPECT_EQ(cancels, 1);
    EXPECT_TRUE(m_Controller.IsSceneDirty());
}

// The question before a quit takes the dialog that asked about a scene change. After Cancel, a Save As is only a save.
TEST_F(SaveBeforeProjectSwitchTests, AQuestionBeforeAQuitEndsTheSceneChangeThatWaited)
{
    m_Controller.RequestNewScene();
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_TRUE(m_Controller.IsSceneChangeAwaitingAnswer());
    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));

    m_Controller.RequestSaveSceneAs();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    EXPECT_FALSE(m_Controller.IsSceneChangeAwaitingAnswer()) << "this Save As opens a new scene";
}

// The answer of each of these dialogs replaces the world, so Play Mode does not start while one waits.
TEST_F(SaveBeforeProjectSwitchTests, TheNameOfANewSceneAndTheRevertQuestionHoldASceneChange)
{
    m_Controller.SetEagerScenePersistence(true);
    m_Controller.RequestNewScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    EXPECT_TRUE(m_Controller.IsSceneChangeAwaitingAnswer()) << "the name of a new scene";
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_FALSE(m_Controller.IsSceneChangeAwaitingAnswer());

    m_Controller.RequestRevertScene();
    ASSERT_NE(m_Controller.GetActiveModalKind(), "");
    EXPECT_TRUE(m_Controller.IsSceneChangeAwaitingAnswer()) << "Revert Scene?";
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_FALSE(m_Controller.IsSceneChangeAwaitingAnswer());
}

TEST_F(SaveBeforeProjectSwitchTests, DontSaveSwitchesAndTheStartupSceneDoesNotAskAgain)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path project = fs::temp_directory_path() / ("ge_switch_dontsave_" + std::to_string(stamp));
    fs::create_directories(project / "Assets");

    int switches = 0;
    bool changesDiscarded = false;
    m_Controller.PromptSaveBefore(
        "opening another project",
        [&switches, &changesDiscarded](bool discarded)
        {
            ++switches;
            changesDiscarded = discarded;
        },
        {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", &error)) << error;
    EXPECT_EQ(switches, 1);
    EXPECT_TRUE(changesDiscarded);

    // The project names no scene, so its open is a new default scene in place of the discarded one.
    m_Controller.CloseSceneForProjectSwitch(project, changesDiscarded);
    m_Controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded=*/false);
    m_Controller.Update(nullptr);
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "the discarded scene was asked about twice";
    EXPECT_FALSE(m_Controller.IsSceneDirty());

    std::error_code ec;
    fs::remove_all(project, ec);
}

// A project switch asked for during Play Mode is refused with the fix, in the form of a scene open's refusal: the
// switch would replace the world that Stop puts back.
TEST_F(SaveBeforeProjectSwitchTests, AProjectOpenAskedForDuringPlayIsRefusedWithTheFix)
{
    m_Controller.SetPlayModeProbe([]() { return true; });
    Editor::TestStubs::LastSceneViewNotice().clear();
    int switches = 0;

    const bool requested = m_Controller.RequestProjectOpen("OtherProject", [&switches](bool) { ++switches; }, {});

    EXPECT_FALSE(requested);
    EXPECT_EQ(switches, 0);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "") << "the refused switch asked to save";
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "\"OtherProject\" did not open: Play Mode is running. Stop Play Mode, then open the project.");
}

// A project that a newer version of the engine saved: the refusal comes before the question about the open scene, the
// notice says what to do, and the project keeps its bytes.
TEST_F(SaveBeforeProjectSwitchTests, AProjectThatANewerEngineSavedIsRefusedBeforeTheQuestion)
{
    const TestUtils::ScopedTempDir project(TestUtils::MakeUniqueTempDirectory("ge_newer_project"));
    const fs::path table = project.Path() / kDefaultAssetDatabaseFile;
    const std::string text =
        TestUtils::AssetTableFormatLine(AssetDatabase::AssetStore_TextJsonl::kFormatVersion + 1) + "\n";
    std::ofstream(table, std::ios::binary) << text;
    int switches = 0;
    int picks = 0;

    EXPECT_FALSE(m_Controller.RequestProjectOpen(
        project.Path(), [&switches](bool) { ++switches; }, [&picks]() { ++picks; }));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(m_Root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(), AssetDatabase::AssetStore_TextJsonl::DescribeNewerVersion(table));
    EXPECT_EQ(picks, 0) << "the picker would come up over the notice";

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("ok", &error)) << error;
    EXPECT_EQ(picks, 1);
    EXPECT_EQ(switches, 0);
    EXPECT_TRUE(m_Controller.IsSceneDirty());
    std::ifstream in(table, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), text);
}

// A folder with the marker of a copy that did not finish misses files of the project, so it does not open.
TEST_F(SaveBeforeProjectSwitchTests, AnUnfinishedCopyOfAProjectIsRefusedBeforeTheQuestion)
{
    const TestUtils::ScopedTempDir project(TestUtils::MakeUniqueTempDirectory("ge_unfinished_project"));
    std::ofstream(project.Path() / Platform::kUnfinishedCopyMarker, std::ios::binary) << Platform::kUnfinishedCopyText;
    int switches = 0;
    int picks = 0;

    EXPECT_FALSE(m_Controller.RequestProjectOpen(
        project.Path(), [&switches](bool) { ++switches; }, [&picks]() { ++picks; }));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("ok", &error)) << error;
    EXPECT_EQ(picks, 1);
    EXPECT_EQ(switches, 0);
    EXPECT_TRUE(m_Controller.IsSceneDirty());
}

// The system does not say if the copy of the project finished, so the project does not open.
TEST_F(SaveBeforeProjectSwitchTests, AProjectWhoseCopyMarkerCannotBeReadIsRefusedBeforeTheQuestion)
{
    const TestUtils::ScopedTempDir project(TestUtils::MakeUniqueTempDirectory("ge_unreadable_marker"));
    const fs::path marker = project.Path() / Platform::kUnfinishedCopyMarker;
    std::ofstream(marker, std::ios::binary) << Platform::kUnfinishedCopyText;
    const ScopedAccessDenied unread(marker, kReadOfFile);
    ASSERT_TRUE(unread.IsDenied());

    EXPECT_FALSE(m_Controller.RequestProjectOpen(project.Path(), [](bool) {}, {}));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
}

// In the browser each new scene gets a name at once. The question for the name waits while the notice about a project
// that does not open is on the screen.
TEST_F(SaveBeforeProjectSwitchTests, TheQuestionForASceneNameWaitsForTheNoticeAboutAProject)
{
    const TestUtils::ScopedTempDir project(TestUtils::MakeUniqueTempDirectory("ge_unfinished_project"));
    std::ofstream(project.Path() / Platform::kUnfinishedCopyMarker, std::ios::binary) << Platform::kUnfinishedCopyText;
    m_Controller.SetEagerScenePersistence(true);
    EXPECT_FALSE(m_Controller.RequestProjectOpen(project.Path(), [](bool) {}, {}));

    m_Controller.Update(nullptr);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("ok", &error)) << error;
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
}

// Play Mode that starts while the save prompt of a project switch waits refuses the switch at the answer, as a
// request during Play is refused.
TEST_F(SaveBeforeProjectSwitchTests, APlayThatStartsWhileTheSavePromptWaitsRefusesTheProjectOpen)
{
    bool playing = false;
    m_Controller.SetPlayModeProbe([&playing]() { return playing; });
    int switches = 0;
    ASSERT_TRUE(m_Controller.RequestProjectOpen("OtherProject", [&switches](bool) { ++switches; }, {}));
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    Editor::TestStubs::LastSceneViewNotice().clear();

    playing = true;
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", &error)) << error;

    EXPECT_EQ(switches, 0) << "the project switched while Play Mode runs";
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "\"OtherProject\" did not open: Play Mode is running. Stop Play Mode, then open the project.");
}

// A project in a folder whose name holds a Greek and a Hebrew letter opens on its startup scene, and the log names
// that scene in UTF-8.
TEST_F(SaveBeforeProjectSwitchTests, AProjectInAFolderWithLettersOutsideTheCodePageOpensOnItsStartupScene)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_switch_two_scripts"));
    const fs::path project = root.Path() / PathFromUtf8("\xCE\xA9\xD7\x90");
    const fs::path scene = project / "Assets" / "Scenes" / "Main.scene";
    fs::create_directories(scene.parent_path());
    std::ofstream(scene) << "{}";
    Editor::SettingsStore settings = Editor::OpenProjectSettings(project);
    settings.SetString(kProjectStartupSceneKey, "Scenes/Main.scene");
    ASSERT_TRUE(settings.Save());

    std::vector<std::string> lines;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        EXPECT_NO_THROW(m_Controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded=*/true));
    }
    const std::string named = "startup scene '" + PathToNativeUtf8(fs::weakly_canonical(scene).lexically_normal()) + "'";
    EXPECT_TRUE(std::any_of(lines.begin(), lines.end(), [&named](const std::string& line)
                            { return line.find(named) != std::string::npos; }))
        << named;
}

// The startup scene of the opened project cannot be read. The scene of the first project does not stay open: the
// components of the opened project replace those of the first one, and a save would write them into its file.
TEST_F(SaveBeforeProjectSwitchTests, AStartupSceneThatCannotBeReadDoesNotKeepTheSceneOfTheFirstProject)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_switch_unreadable"));
    const fs::path firstScene = root.Path() / "First" / "Assets" / "First.scene";
    const fs::path project = root.Path() / "Second";
    const fs::path scene = project / "Assets" / "Scenes" / "Main.scene";
    fs::create_directories(firstScene.parent_path());
    fs::create_directories(scene.parent_path());
    std::ofstream(scene) << "<<<<<<< HEAD\n{}\n=======\n{}\n>>>>>>> other\n";
    Editor::SettingsStore settings = Editor::OpenProjectSettings(project);
    settings.SetString(kProjectStartupSceneKey, "Scenes/Main.scene");
    ASSERT_TRUE(settings.Save());

    m_World.Create(Components::MakeName("OfTheFirstProject"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(firstScene));
    ASSERT_TRUE(m_Controller.GetActiveScenePath().has_value());

    m_Controller.CloseSceneForProjectSwitch(project, /*changesDiscarded=*/false);
    m_Controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded=*/false);
    m_Controller.Update(nullptr);
    EXPECT_FALSE(m_Controller.GetActiveScenePath().has_value()) << "a save writes into the file of the first project";
    m_World.Query<ECS::Read<Components::Name>>().Each(
        [](const Components::Name& name)
        { EXPECT_NE(name.View(), "OfTheFirstProject") << "the scene of the first project stays open"; });
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "loadFailed") << "nothing says that the startup scene did not open";
}

// Under eager persistence a project that names no startup scene asks for the name of a new one. The scene of the first
// project does not stay open behind the question, nor after Cancel. The untitled scene of the switch asks for no name.
TEST_F(SaveBeforeProjectSwitchTests, TheNameQuestionOfANewSceneDoesNotKeepTheSceneOfTheFirstProject)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_switch_eager"));
    const fs::path firstScene = root.Path() / "First" / "Assets" / "First.scene";
    const fs::path project = root.Path() / "Second";
    fs::create_directories(firstScene.parent_path());
    fs::create_directories(project / "Assets");
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(firstScene));

    m_Controller.CloseSceneForProjectSwitch(project, /*changesDiscarded=*/false);
    m_Controller.SetEagerScenePersistence(true);
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "") << "the question for a name comes before the scene of the project";
    m_Controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded=*/false);
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    EXPECT_FALSE(m_Controller.GetActiveScenePath().has_value()) << "the scene of the first project stays open";
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", &error)) << error;
    m_Controller.Update(nullptr);
    EXPECT_FALSE(m_Controller.GetActiveScenePath().has_value()) << "Cancel brought the first scene back";
}

// While a project switch runs, no scene of the first project opens and Play does not start: the C++ modules of the
// other project would load over that world.
TEST_F(SaveBeforeProjectSwitchTests, NoSceneOpensAndPlayDoesNotStartWhileTheProjectSwitchRuns)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_switch_runs"));
    const fs::path firstScene = root.Path() / "First.scene";
    const fs::path project = root.Path() / "Second";
    fs::create_directories(project / "Assets");
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(firstScene));
    ASSERT_TRUE(m_Controller.RequestOpenScene(firstScene, /*additive=*/false));

    m_Controller.CloseSceneForProjectSwitch(project, /*changesDiscarded=*/false);
    m_Controller.Update(nullptr);
    EXPECT_FALSE(m_Controller.GetActiveScenePath().has_value()) << "an open from before the switch ran";

    std::string error;
    EXPECT_FALSE(m_Controller.RequestOpenScene(firstScene, /*additive=*/false,
                                               Editor::SceneEditorController::OpenRestorePolicy::Prompt, &error));
    EXPECT_EQ(error, "\"First.scene\" did not open: the project \"Second\" is opening.");
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), error);
    m_Controller.RequestNewScene();
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "A new scene did not open: the project \"Second\" is opening.");
    Editor::PlayModeManager playMode;
    playMode.SetWorld(&m_World);
    playMode.SetChangeNotifications(&m_Notifications);
    playMode.SetSceneEditor(&m_Controller);
    playMode.EnterPlayMode();
    const Editor::PlayModeState state = playMode.GetState();
    if (state != Editor::PlayModeState::Edit)
        playMode.ExitPlayMode();
    EXPECT_EQ(state, Editor::PlayModeState::Edit);

    m_Controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded=*/false);
    EXPECT_TRUE(m_Controller.RequestOpenScene(firstScene, /*additive=*/false)) << "the end of the switch opens no scene";
}

// A dialog of the first project can be open when a project switch starts. It closes with the scene, because its answer
// would act on the second project: Revert, for one, would replace the next changed scene with no question.
TEST_F(SaveBeforeProjectSwitchTests, TheDialogsOfTheFirstProjectCloseWithItsScene)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_switch_dialogs"));
    EXPECT_FALSE(m_Controller.RequestOpenScene("Notes.txt", /*additive=*/false));
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "notice");
    m_Controller.CloseSceneForProjectSwitch(root.Path(), /*changesDiscarded=*/true);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "");
    m_Controller.ReopenSceneAfterFailedProjectSwitch();

    m_World.CreateEntity();
    m_Controller.MarkSceneDirty();
    m_Controller.RequestRevertScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "revertScene");
    m_Controller.CloseSceneForProjectSwitch(root.Path(), /*changesDiscarded=*/true);
    EXPECT_FALSE(m_Controller.RespondToActiveModal("confirm", nullptr));

    m_World.CreateEntity();
    m_Controller.MarkSceneDirty();
    m_Controller.OpenProjectStartupScene(root.Path(), /*outgoingChangesDiscarded=*/false);
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges") << "the changed scene was replaced without a question";
}

// The save question and the Save As dialog close too, and the quit that waits for them ends. Save As has the folder of
// the first project, so it would write the scene of the second project there.
TEST_F(SaveBeforeProjectSwitchTests, ASaveThatWaitsInTheFirstProjectEndsWithItsScene)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_switch_save_as"));
    for (const char* dialog : {"saveChanges", "saveAs"})
    {
        SCOPED_TRACE(dialog);
        int quits = 0;
        int cancels = 0;
        m_World.CreateEntity();
        m_Controller.MarkSceneDirty();
        m_Controller.PromptSaveBefore("quitting", [&quits](bool) { ++quits; }, [&cancels]() { ++cancels; });
        if (std::string_view(dialog) == "saveAs")
            ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr)); // an untitled scene asks for a name
        ASSERT_EQ(m_Controller.GetActiveModalKind(), dialog);

        m_Controller.CloseSceneForProjectSwitch(root.Path(), /*changesDiscarded=*/true);
        EXPECT_EQ(m_Controller.GetActiveModalKind(), "");
        EXPECT_EQ(quits, 0);
        EXPECT_EQ(cancels, 1) << "the quit waits for a save in the second project";
        m_Controller.ReopenSceneAfterFailedProjectSwitch();
    }
}

// A project switch that fails opens the scene that it closed again, with what the user chose about its changes.
TEST_F(SaveBeforeProjectSwitchTests, ASwitchThatFailsOpensTheClosedSceneAsTheUserLeftIt)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_switch_fails"));
    const fs::path scene = root.Path() / "First.scene";
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(scene));

    // Adds the entity `name`, answers the question of a switch, and returns whether the scene that is open after the
    // failure holds the entity.
    const auto keepsTheEntity = [this, &scene](const char* name, const char* answer)
    {
        m_World.Create(Components::MakeName(name));
        m_Controller.MarkSceneDirty();
        EXPECT_TRUE(m_Controller.RequestProjectOpen(
            "OtherProject",
            [this](bool discarded) { m_Controller.CloseSceneForProjectSwitch("OtherProject", discarded); }, {}));
        EXPECT_TRUE(m_Controller.RespondToActiveModal(answer, nullptr));
        EXPECT_FALSE(m_Controller.GetActiveScenePath().has_value()) << answer;
        m_Controller.ReopenSceneAfterFailedProjectSwitch();
        m_Controller.Update(nullptr);
        EXPECT_EQ(m_Controller.GetActiveScenePath(), std::optional<fs::path>(scene)) << answer;
        bool found = false;
        m_World.Query<ECS::Read<Components::Name>>().Each([&found, name](const Components::Name& entityName)
                                                          { found = found || entityName.View() == name; });
        return found;
    };
    EXPECT_TRUE(keepsTheEntity("AddedAndSaved", "save"));
    EXPECT_FALSE(keepsTheEntity("AddedAndDiscarded", "dontSave"));
}

namespace
{
// Two projects in folders of their own. The first one is open with a saved scene that holds a prefab instance, and the
// scene has one unsaved change. The project source and the workspace of the engine are put back at the end.
class ProjectSwitchBackupTests : public SaveBeforeProjectSwitchTests
{
  protected:
    void SetUp() override
    {
        SaveBeforeProjectSwitchTests::SetUp();
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        const fs::path prefab = m_First / "Assets" / "Crate.prefab";
        fs::create_directories(prefab.parent_path());
        fs::create_directories(m_Second / "Assets");
        std::ofstream(prefab) << "[prefab version=1]\n[entity id=\"root\"]\n";

        ASSERT_NO_FATAL_FAILURE(m_Project.Open(m_First));
        ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(prefab).IsOk());
        Components::Transform place{};
        place.SetIdentity();
        ASSERT_TRUE(Editor::PrefabService(assets).Place(m_World, prefab, place, {}).IsValid());
        ASSERT_NE(m_Controller.GetDocument(), nullptr);
        ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(m_Scene));
        ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(m_Scene).IsOk());
        m_World.CreateEntity();
        m_Controller.MarkSceneDirty();
    }

    // Opens the scene of the first project after a visit to the second one.
    void ReturnToTheFirstProject()
    {
        ASSERT_NO_FATAL_FAILURE(m_Project.Open(m_Second));
        ASSERT_NO_FATAL_FAILURE(m_Project.Open(m_First));
        m_Controller.ReopenSceneAfterFailedProjectSwitch();
        m_Controller.Update(nullptr);
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_switch_backup")};
    const fs::path m_First = m_Root.Path() / "First";
    const fs::path m_Second = m_Root.Path() / "Second";
    const fs::path m_Scene = m_First / "Assets" / "First.scene";

  private:
    EditorTesting::ScopedProjectSource m_Project;
};
} // namespace

// The notice of a save that could not write everything can stay open between the answer and the switch. A change in
// that time goes into the autosave backup, and the next open of the scene offers it. A later switch leaves the
// question without an answer and keeps the backup.
TEST_F(ProjectSwitchBackupTests, AChangeAfterTheSaveQuestionIsOfferedAtTheNextOpenOfTheScene)
{
    m_Controller.CloseSceneForProjectSwitch(m_Second, /*changesDiscarded=*/false);
    EXPECT_FALSE(m_Controller.GetActiveScenePath().has_value());
    ASSERT_NO_FATAL_FAILURE(ReturnToTheFirstProject());
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "restoreBackup") << "the change is lost";

    m_Controller.CloseSceneForProjectSwitch(m_Second, /*changesDiscarded=*/false);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "") << "the question stays open over the other project";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Scene).RecoveryPending());
}

// Don't Save also ends the autosave backup of the discarded changes.
TEST_F(ProjectSwitchBackupTests, AfterDontSaveTheNextOpenOfTheSceneOffersNothing)
{
    ASSERT_EQ(m_Controller.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    m_Controller.CloseSceneForProjectSwitch(m_Second, /*changesDiscarded=*/true);
    ASSERT_NO_FATAL_FAILURE(ReturnToTheFirstProject());
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "") << "the discarded changes come back";
    EXPECT_EQ(m_Controller.GetActiveScenePath(), std::optional<fs::path>(m_Scene));
}

// Don't Save answers the action it was asked for. When that action ends without changing the scene
// (a quit that a later prompt cancels, a switch that is refused), the next scene change still asks.
TEST_F(SaveBeforeProjectSwitchTests, DontSaveForAnActionThatEndsEarlyStillAsksAtTheNextSceneChange)
{
    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", &error)) << error;

    m_Controller.RequestNewScene();
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges") << "the dirty scene was replaced without asking";
    EXPECT_TRUE(m_Controller.IsSceneDirty());
}

namespace
{

fs::path UniqueAssetTempDirPath(std::string_view prefix)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return EngineCore::GetInstance().GetAssetManager().GetAssetRoot() /
           (std::string(prefix) + std::to_string(stamp));
}

ECS::EntityHandle AddBakingMeshSurface(ECS::World& world, std::string_view name, uint32_t done, uint32_t total)
{
    Components::NavigationSurface meshSurface{};
    meshSurface.Mode = Components::NavigationSurfaceMode::Mesh;
    meshSurface.BakePhase = Components::NavigationBakePhase::Baking;
    meshSurface.BakeDone = done;
    meshSurface.BakeTotal = total;
    const ECS::EntityHandle meshEntity = world.Create(meshSurface).GetHandle();
    world.AddComponentImmediate(meshEntity, Components::MakeName(name));
    world.ProcessCommands();
    return meshEntity;
}

void AddBakingMeshAndGridSurfaces(ECS::World& world)
{
    (void)AddBakingMeshSurface(world, "Plaza Nav", 1u, 4u);

    Components::NavigationSurface gridSurface{};
    gridSurface.Mode = Components::NavigationSurfaceMode::Grid;
    gridSurface.BakePhase = Components::NavigationBakePhase::Baking;
    gridSurface.BakeTotal = 64;
    const ECS::EntityHandle gridEntity = world.Create(gridSurface).GetHandle();
    world.AddComponentImmediate(gridEntity, Components::Name("Grid Nav"));
    world.ProcessCommands();
}

SaveSceneAsModal* FindSaveAsModal(UIElement& root)
{
    for (const auto& child : root.GetChildren())
    {
        if (auto* saveAs = dynamic_cast<SaveSceneAsModal*>(child.get()))
            return saveAs;
    }
    return nullptr;
}

void AppendDialogWords(const UIElement& element, std::string& out)
{
    if (const auto* label = dynamic_cast<const Label*>(&element))
    {
        if (label->HasClass("markdown-word"))
            out += label->GetText();
        return;
    }
    for (const auto& child : element.GetChildren())
    {
        if (child)
            AppendDialogWords(*child, out);
    }
}

std::string VisibleSaveChangesPromptText(UIElement& root)
{
    const auto* markdown = dynamic_cast<const MarkdownText*>(root.FindById("scene-save-changes-markdown"_sid));
    if (markdown && !markdown->HasClass("hidden"))
    {
        std::string text;
        for (size_t index = 0; index < markdown->GetChildren().size(); ++index)
        {
            const UIElement* block = markdown->GetChildren()[index].get();
            if (!block)
                continue;
            if (index > 0)
                text += block->HasClass("markdown-list-continued") ? "\n" : "\n\n";
            if (block->HasClass("markdown-list-item"))
                text += "- ";
            AppendDialogWords(*block, text);
        }
        return text;
    }
    const auto* plain = dynamic_cast<const Label*>(root.FindById("scene-save-changes-message"_sid));
    return (plain && !plain->HasClass("hidden")) ? plain->GetText() : std::string();
}

size_t CountSaveChangesListItems(UIElement& root)
{
    const auto* markdown = dynamic_cast<const MarkdownText*>(root.FindById("scene-save-changes-markdown"_sid));
    if (!markdown || markdown->HasClass("hidden"))
        return 0;
    size_t count = 0;
    for (const auto& child : markdown->GetChildren())
    {
        if (child && child->HasClass("markdown-list-item"))
            ++count;
    }
    return count;
}

std::string NoBreakStatus(std::string_view text)
{
    return ReplaceAll(std::string(text), " ", kNoBreakSpace);
}

std::string TwoDigitSurfaceNumber(size_t number)
{
    return number < 10u ? ("0" + std::to_string(number)) : std::to_string(number);
}

void ClearRecordedSceneViewNotices()
{
    Editor::TestStubs::LastSceneViewNotice().clear();
    Editor::TestStubs::LastSceneViewNoticeAction() = {};
    Editor::TestStubs::SceneViewNoticeCount() = 0;
}

class ScopedNavigationService
{
  public:
    ScopedNavigationService() : m_InitializedHere(PathfindingECS::NavigationService::TryGet() == nullptr)
    {
        if (m_InitializedHere)
            PathfindingECS::NavigationService::Initialize();
    }

    ~ScopedNavigationService()
    {
        if (m_InitializedHere)
            PathfindingECS::NavigationService::Shutdown();
    }

  private:
    bool m_InitializedHere = false;
};

} // namespace

// Quitting while a mesh navigation surface is baking warns in the save-before-action dialog so the
// user can cancel and wait for the bake before the editor exits; grid surfaces stay quiet.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeWarnsAboutBakingNavigationSurfaceAndCancelStaysInScene)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavBakeCancel_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    int proceeded = 0;
    int canceled = 0;
    m_Controller.PromptSaveBefore("quitting", [&proceeded](bool) { ++proceeded; }, [&canceled]() { ++canceled; });

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    const auto* title = dynamic_cast<const Label*>(m_Root.FindById("scene-save-changes-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Save scene?");
    const std::string promptText = VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(promptText,
              "Save changes to the scene before quitting?\n\n"
              "Navigation surface \"Plaza Nav\" has not finished its bake (" +
                  NoBreakStatus("1 of 4 tiles") +
                  ").\n\n"
                  "Saving now skips its baked navigation data. The scene will bake any missing or outdated tiles the "
                  "next time it opens. Cancel to stay in the scene until the bake finishes.");
    EXPECT_EQ(promptText.find("Baking:"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("is still baking"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("Save again after the bake finishes"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("Grid Nav"), std::string::npos) << promptText;

    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");
    const auto* dontSaveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-dont-save"_sid));
    ASSERT_NE(dontSaveButton, nullptr);
    EXPECT_EQ(dontSaveButton->GetText(), "Don't Save");
    const auto* cancelButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-cancel"_sid));
    ASSERT_NE(cancelButton, nullptr);
    EXPECT_EQ(cancelButton->GetText(), "Cancel");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", &error)) << error;
    EXPECT_EQ(proceeded, 0);
    EXPECT_EQ(canceled, 1);
    EXPECT_TRUE(m_Controller.IsSceneDirty());
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty());
}

// Choosing Save Without Baked Navigation Data on quit saves the scene and runs the quit callback
// without opening an unactionable post-save notice modal.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeSaveProceedsWithoutPostSaveNoticeWhenNavigationBakeIsInProgress)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavBakeProceed_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    int proceeded = 0;
    bool discarded = true;
    m_Controller.PromptSaveBefore(
        "quitting",
        [&proceeded, &discarded](bool changesDiscarded)
        {
            ++proceeded;
            discarded = changesDiscarded;
        },
        {});

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ClearRecordedSceneViewNotices();
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", &error)) << error;

    EXPECT_EQ(proceeded, 1);
    EXPECT_FALSE(discarded);
    EXPECT_FALSE(m_Controller.IsSceneDirty());
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "expected no post-save notice on quit";
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u) << "expected no passive Scene View notice on quit";
}

// Switching scenes while a mesh navigation surface is baking warns before the switch; Save proceeds
// into the next scene without an unactionable post-save notice.
TEST_F(SaveBeforeProjectSwitchTests, SceneSwitchPromptWarnsBeforeSwitchingAndProceedsWithoutPostSaveNotice)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SceneSwitchNavBake_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    m_Controller.RequestNewScene();
    m_Controller.Update(nullptr);

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    const std::string promptText = VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(promptText.find("Save before changing scenes?"), std::string::npos) << promptText;
    EXPECT_NE(promptText.find("Navigation surface \"Plaza Nav\" has not finished its bake (" +
                              NoBreakStatus("1 of 4 tiles") + ")."),
              std::string::npos)
        << promptText;
    EXPECT_EQ(promptText.find("Baking:"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("Save again after the bake finishes"), std::string::npos) << promptText;
    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", &error)) << error;
    m_Controller.Update(nullptr);
    EXPECT_TRUE(m_Controller.GetActiveScenePath().has_value());
    EXPECT_TRUE(m_Controller.IsSceneDirty());

    m_Controller.RequestNewScene();
    m_Controller.Update(nullptr);
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ClearRecordedSceneViewNotices();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", &error)) << error;
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "expected no post-save notice before switching scenes";
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);

    m_Controller.Update(nullptr);
    EXPECT_FALSE(m_Controller.GetActiveScenePath().has_value());
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty());
}

// An untitled dirty scene with a baking navigation surface warns in PromptSaveBefore, then finishes
// Save As and runs the pending action without opening a post-save notice modal.
TEST_F(SaveBeforeProjectSwitchTests, SaveBeforeActionUntitledSaveAsProceedsWithoutPostSaveNotice)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeUntitledNavBake_"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    int proceeded = 0;
    bool discarded = true;
    m_Controller.PromptSaveBefore(
        "opening another project",
        [&proceeded, &discarded](bool changesDiscarded)
        {
            ++proceeded;
            discarded = changesDiscarded;
        },
        {});

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", &error)) << error;
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveAs");

    SaveSceneAsModal* saveAs = FindSaveAsModal(m_Root);
    ASSERT_NE(saveAs, nullptr);
    saveAs->Show(tempDir.Path());
    auto* nameField = dynamic_cast<TextField*>(saveAs->FindById("save-scene-as-name"_sid));
    ASSERT_NE(nameField, nullptr);
    nameField->SetValue("SavedBeforeSwitch");
    auto* commitButton = dynamic_cast<Button*>(saveAs->FindById("save-scene-as-save"_sid));
    ASSERT_NE(commitButton, nullptr);
    ClearRecordedSceneViewNotices();
    commitButton->TriggerClick();

    EXPECT_EQ(proceeded, 1);
    EXPECT_FALSE(discarded);
    EXPECT_TRUE(fs::exists(tempDir.Path() / "SavedBeforeSwitch.scene"));
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "expected no post-save notice after Save As before switch";
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
}

// Save As also closes while it asks to replace a file. There, its first Cancel takes back only that question.
TEST_F(SaveBeforeProjectSwitchTests, ASaveAsThatAsksToReplaceAFileEndsWithItsScene)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SwitchReplaceQuestion_"));
    fs::create_directories(tempDir.Path());
    std::ofstream(tempDir.Path() / "Level.scene") << "[scene name=\"Level\" version=1]\n";
    int quits = 0;
    int cancels = 0;
    m_Controller.PromptSaveBefore("quitting", [&quits](bool) { ++quits; }, [&cancels]() { ++cancels; });
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    SaveSceneAsModal* saveAs = FindSaveAsModal(m_Root);
    ASSERT_NE(saveAs, nullptr);
    saveAs->Show(tempDir.Path());
    auto* nameField = dynamic_cast<TextField*>(saveAs->FindById("save-scene-as-name"_sid));
    ASSERT_NE(nameField, nullptr);
    nameField->SetValue("Level");
    auto* saveButton = dynamic_cast<Button*>(saveAs->FindById("save-scene-as-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    saveButton->TriggerClick();
    ASSERT_EQ(saveButton->GetText(), "Overwrite");

    m_Controller.CloseSceneForProjectSwitch(tempDir.Path(), /*changesDiscarded=*/true);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "");
    EXPECT_EQ(quits, 0);
    EXPECT_EQ(cancels, 1) << "the quit waits for a save in the second project";
}

// Multiple baking mesh surfaces are listed together in a hanging-indent bullet list in the
// save-before-action dialog.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeListsMultipleBakingNavigationSurfaces)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeMultiNavBake_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    (void)AddBakingMeshSurface(m_World, "Courtyard Nav", 2u, 8u);
    m_Controller.MarkSceneDirty();

    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});

    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(CountSaveChangesListItems(m_Root), 2u);
    const std::string promptText = VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(promptText,
              "Save changes to the scene before quitting?\n\n"
              "These navigation surfaces have not finished their bakes:\n\n"
              "- \"Plaza Nav\" (" +
                  NoBreakStatus("1 of 4 tiles") + ")\n- \"Courtyard Nav\" (" + NoBreakStatus("2 of 8 tiles") +
                  ")\n\n"
                  "Saving now skips their baked navigation data. The scene will bake any missing or outdated tiles "
                  "the next time it opens. Cancel to stay in the scene until the bakes finish.");
    EXPECT_EQ(promptText.find("Baking:"), std::string::npos) << promptText;
    EXPECT_EQ(promptText.find("are still baking"), std::string::npos) << promptText;
}

// Finishing a navigation bake while the save-before-action dialog is open refreshes the dialog back
// to the normal Save button only when the NavigationSurface column and bake state change, skipping
// unchanged frames.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeRefreshesWhenNavigationBakeProgressesAndFinishes)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavBakeRefresh_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    AddBakingMeshAndGridSurfaces(m_World);
    m_Controller.MarkSceneDirty();

    int proceeded = 0;
    m_Controller.PromptSaveBefore("quitting", [&proceeded](bool) { ++proceeded; }, {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("(" + NoBreakStatus("1 of 4 tiles") + ")"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root).find("Baking:"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    ECS::EntityHandle meshEntity{};
    m_World.Query<ECS::Read<Components::NavigationSurface>>().Each(
        [&meshEntity](ECS::EntityHandle entity, const Components::NavigationSurface& surface)
        {
            if (surface.Mode == Components::NavigationSurfaceMode::Mesh)
                meshEntity = entity;
        });
    ASSERT_TRUE(meshEntity.IsValid());

    auto* meshSurface = m_World.GetComponentForWrite<Components::NavigationSurface>(meshEntity);
    ASSERT_NE(meshSurface, nullptr);
    meshSurface->BakeDone = 3;
    m_Controller.Update(nullptr);

    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("(" + NoBreakStatus("3 of 4 tiles") + ")"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    // Mutate via the existing pointer without a new write grant: the ChangeGate skips the rebuild
    // on an unchanged frame.
    meshSurface->BakeDone = 2;
    m_Controller.Update(nullptr);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("(" + NoBreakStatus("3 of 4 tiles") + ")"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    auto* finishedSurface = m_World.GetComponentForWrite<Components::NavigationSurface>(meshEntity);
    ASSERT_NE(finishedSurface, nullptr);
    finishedSurface->BakePhase = Components::NavigationBakePhase::Baked;
    finishedSurface->BakeDone = 4;
    m_Controller.Update(nullptr);

    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(saveButton->GetText(), "Save");
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root), "Save changes to the scene before quitting?");
    const UIElement* markdown = m_Root.FindById("scene-save-changes-markdown"_sid);
    ASSERT_NE(markdown, nullptr);
    EXPECT_TRUE(markdown->HasClass("hidden"));

    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", &error)) << error;
    EXPECT_EQ(proceeded, 1);
    EXPECT_FALSE(m_Controller.IsSceneDirty());
}

// NavigationSurfaceSystem visits every surface with Write<NavigationSurface> every frame even when
// no bake field changes; the bake-state digest still skips rebuilding the open dialog until a mesh
// surface's phase, completed count, or total count actually changes.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeSkipsRebuildWhenNavigationSystemStampsUnchangedBakeState)
{
    const ScopedNavigationService navigationService;
    PathfindingECS::RegisterNavigationWorldHooks(m_World);

    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavSystemDigest_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));

    // Transform without WorldTransform keeps the surface unplaced so NavigationSurfaceSystem::Update
    // visits it through Write<NavigationSurface> without launching background bake jobs.
    const ECS::EntityHandle meshEntity = AddBakingMeshSurface(m_World, "Plaza Nav", 1u, 4u);
    m_World.AddComponentImmediate(meshEntity, Components::Transform{});
    m_World.ProcessCommands();

    PathfindingECS::NavigationSurfaceSystem navigationSystem;
    navigationSystem.Update(m_World, 1.0f / 60.0f);
    m_World.ProcessCommands();
    m_Controller.MarkSceneDirty();

    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Plaza Nav"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    // Rename the entity without changing any NavigationSurface field, then run NavigationSurfaceSystem
    // and a no-op Write<NavigationSurface> query to stamp the column version: the digest skips the rebuild.
    auto* entityName = m_World.GetComponentForWrite<Components::Name>(meshEntity);
    ASSERT_NE(entityName, nullptr);
    *entityName = Components::Name("Renamed While Idle");

    navigationSystem.Update(m_World, 1.0f / 60.0f);
    m_World.ProcessCommands();
    m_Controller.Update(nullptr);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Plaza Nav"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root).find("Renamed While Idle"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    m_World.Query<ECS::Write<Components::NavigationSurface>>().Each(
        [](ECS::EntityHandle, Components::NavigationSurface&) {});
    m_Controller.Update(nullptr);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Plaza Nav"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root).find("Renamed While Idle"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    // Advancing a mesh bake field changes the digest and rebuilds the dialog immediately.
    auto* surface = m_World.GetComponentForWrite<Components::NavigationSurface>(meshEntity);
    ASSERT_NE(surface, nullptr);
    surface->BakeDone = 2;
    m_Controller.Update(nullptr);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Renamed While Idle"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("(" + NoBreakStatus("2 of 4 tiles") + ")"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);
}

// Removing the last baking navigation surface while the save-before-action dialog is open refreshes
// once back to the plain Save button even though zero navigation surfaces remain in the world.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeRevertsToPlainSaveWhenBakingSurfaceIsRemovedWhileOpen)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeNavBakeRemove_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));
    const ECS::EntityHandle meshEntity = AddBakingMeshSurface(m_World, "Plaza Nav", 1u, 4u);
    m_Controller.MarkSceneDirty();

    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    const auto* saveButton = dynamic_cast<const Button*>(m_Root.FindById("scene-save-changes-save"_sid));
    ASSERT_NE(saveButton, nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save Without Baked Navigation Data");
    EXPECT_NE(VisibleSaveChangesPromptText(m_Root).find("Plaza Nav"), std::string::npos)
        << VisibleSaveChangesPromptText(m_Root);

    m_World.DestroyEntity(meshEntity);
    m_World.ProcessCommands();
    m_Controller.Update(nullptr);

    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(saveButton->GetText(), "Save");
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root), "Save changes to the scene before quitting?");

    // A second idle frame with zero navigation surfaces stays clean on the early-out path.
    m_Controller.Update(nullptr);
    EXPECT_EQ(saveButton->GetText(), "Save");
    EXPECT_EQ(VisibleSaveChangesPromptText(m_Root), "Save changes to the scene before quitting?");
}

// The save-before-action dialog shows six or seven baking surfaces whole and cuts a longer list to
// six followed by "and N more surfaces.", so the closing action sentence stays in view without
// scrolling; only the scene dialog uses 560 px.
TEST_F(SaveBeforeProjectSwitchTests, PromptSaveBeforeCapsDisplayedSurfacesAtSixAndSizesSceneModalOnly)
{
    const TestUtils::ScopedTempDir tempDir(UniqueAssetTempDirPath("SaveBeforeCapSix_"));
    ASSERT_NE(m_Controller.GetDocument(), nullptr);
    ASSERT_TRUE(m_Controller.GetDocument()->SaveAs(tempDir.Path() / "Level.scene"));

    for (size_t index = 1; index <= 6; ++index)
        (void)AddBakingMeshSurface(m_World, "District " + TwoDigitSurfaceNumber(index) + " Nav",
                                   static_cast<uint32_t>(index), 64u);
    m_Controller.MarkSceneDirty();

    // 6 surfaces: all 6 listed with no overflow line.
    m_Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_EQ(CountSaveChangesListItems(m_Root), 6u);
    const std::string promptSix = VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(promptSix.find("\"District 06 Nav\""), std::string::npos) << promptSix;
    EXPECT_EQ(promptSix.find(" more "), std::string::npos) << promptSix;

    // 7 surfaces: a cut would hide one entry, so all 7 are listed.
    (void)AddBakingMeshSurface(m_World, "District 07 Nav", 7u, 64u);
    m_Controller.Update(nullptr);
    EXPECT_EQ(CountSaveChangesListItems(m_Root), 7u);
    const std::string promptSeven = VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(promptSeven.find("\"District 07 Nav\""), std::string::npos) << promptSeven;
    EXPECT_EQ(promptSeven.find(" more "), std::string::npos) << promptSeven;

    // 22 surfaces: first 6 listed + "and 16 more surfaces." with the result sentence intact.
    for (size_t index = 8; index <= 22; ++index)
        (void)AddBakingMeshSurface(m_World, "District " + TwoDigitSurfaceNumber(index) + " Nav",
                                   static_cast<uint32_t>(index), 64u);
    m_Controller.Update(nullptr);
    EXPECT_EQ(CountSaveChangesListItems(m_Root), 6u);
    const std::string promptTwentyTwo = VisibleSaveChangesPromptText(m_Root);
    EXPECT_NE(promptTwentyTwo.find("\"District 01 Nav\""), std::string::npos) << promptTwentyTwo;
    EXPECT_NE(promptTwentyTwo.find("\"District 06 Nav\""), std::string::npos) << promptTwentyTwo;
    EXPECT_EQ(promptTwentyTwo.find("\"District 07 Nav\""), std::string::npos) << promptTwentyTwo;
    EXPECT_EQ(promptTwentyTwo.find("\"District 22 Nav\""), std::string::npos) << promptTwentyTwo;
    EXPECT_NE(promptTwentyTwo.find("\n\nand 16 more surfaces.\n\n"), std::string::npos) << promptTwentyTwo;
    EXPECT_NE(promptTwentyTwo.find("Saving now skips their baked navigation data. The scene will bake any missing or "
                                   "outdated tiles the next time it opens. Cancel to stay in the scene until the bakes "
                                   "finish."),
              std::string::npos)
        << promptTwentyTwo;

    // Scene dialog takes modal-window-560; default SaveSceneChangesModal instances keep modal-window-520.
    const UIElement* sceneWindow = m_Root.FindById("scene-save-changes-window"_sid);
    ASSERT_NE(sceneWindow, nullptr);
    EXPECT_TRUE(sceneWindow->HasClass("modal-window-560"));
    EXPECT_FALSE(sceneWindow->HasClass("modal-window-520"));

    SaveSceneChangesModal defaultModal("other");
    const UIElement* defaultWindow = defaultModal.FindById("other-save-changes-window"_sid);
    ASSERT_NE(defaultWindow, nullptr);
    EXPECT_TRUE(defaultWindow->HasClass("modal-window-520"));
    EXPECT_FALSE(defaultWindow->HasClass("modal-window-560"));
}
