// The file of the open scene gets another name or another folder: the document follows its file, so a save, the
// autosave backup and its recovery belong to the file where it is now.

#include "Scene/SceneDocumentManager.h"

#include "Assets/AssetRename.h"
#include "EditorChangeNotifications.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneEditorController.h"
#include "UndoRedo/RenameAssetCommand.h"

#include "LogCapture.h"
#include "ScopedEditorUserDataRoot.h"
#include "ScopedProjectSource.h"
#include "SceneViewNoticeRecorder.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Components/SceneSubsceneInstance.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Scene/SceneIO.h"
#include "UI/UIElement.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;

// A project in a folder of its own with the open scene Levels/House.scene. The saved scene holds "Lamp"; the open one
// also holds "Door", which is not saved.
class SceneFileMoveTests : public EditorTesting::SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        fs::create_directories(m_House.parent_path());
        fs::create_directories(m_Other / "Assets");
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
        m_Document.SetWorld(&m_World);
        Add("Lamp");
        ASSERT_TRUE(m_Document.SaveAs(m_House));
        ASSERT_FALSE(Assets().GetRegistry().GetAssetGUID(m_House).IsNull());
        m_SavedHouse = ReadText(m_House);
        Add("Door");
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    // The registry of an editor that starts again: it reads the asset database that the last session wrote. Another
    // program can delete a scene while no editor runs.
    void StartTheProjectAgain(const std::optional<fs::path>& deleted = std::nullopt)
    {
        ASSERT_TRUE(Assets().GetRegistry().SaveToFile({}));
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Other));
        if (deleted)
            ASSERT_TRUE(fs::remove(*deleted));
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
    }

    // As the Assets panel moves a scene file.
    static void Rename(const fs::path& from, const fs::path& to)
    {
        fs::rename(from, to);
        ASSERT_TRUE(Assets().RenameAssetPath(from, to));
    }
    void RenameHouseToBarn() { Rename(m_House, m_Barn); }

    // The project has a second scene, Levels/Barn.scene, with a backup.
    void BackUpBarn()
    {
        std::ofstream(m_Barn, std::ios::binary) << m_SavedHouse;
        ASSERT_TRUE(Assets().GetRegistry().RegisterAssetByPath(m_Barn).IsOk());
        ASSERT_NO_FATAL_FAILURE(OpenAndAutosave(m_Barn, m_Barn));
    }

    // The open scene House has a backup too.
    void BackUpHouseAndBarn()
    {
        ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        ASSERT_NO_FATAL_FAILURE(BackUpBarn());
    }

    void MoveBarnWithItsBackupOverTheOpenHouse()
    {
        ASSERT_NO_FATAL_FAILURE(BackUpBarn());
        ASSERT_TRUE(m_Document.OpenSceneReplace(m_House));
        ASSERT_NO_FATAL_FAILURE(Rename(m_Barn, m_House));
    }

    // Shed keeps the GUID of the name Barn until the next start.
    void RenameBarnToShedAndHouseToBarn()
    {
        ASSERT_NO_FATAL_FAILURE(BackUpHouseAndBarn());
        ASSERT_NO_FATAL_FAILURE(Rename(m_Barn, m_Shed));
        ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    }

    // One session renamed Barn to Shed and House to Barn, and closed. The next one made a backup of Barn and crashed
    // before it wrote the asset database, and another program deleted Barn. So the GUID of the path of Barn leads to
    // Shed.
    void StartAfterTheSceneThatTookTheNameBarnIsLost()
    {
        const fs::path database = m_Project / "AssetDatabase.assetdb";
        std::ofstream(m_Barn, std::ios::binary) << m_SavedHouse;
        ASSERT_TRUE(Assets().GetRegistry().SaveToFile({}));
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Other));
        {
            JobSystem::WorkStealingThreadPool pool{2};
            AssetSourceDesc source;
            source.Alias = kAssetSourceAliasProject;
            source.Root = m_Project / "Assets";
            source.AuthoritativeDbFile = database;
            source.CacheRoot = m_Project / ".Cache" / "AssetDatabase";
            AssetRegistry lastSession;
            ASSERT_TRUE(lastSession.Initialize(&pool) && lastSession.RegisterSource(source));
            lastSession.WaitForStartupScan();
            fs::rename(m_Barn, m_Shed);
            ASSERT_TRUE(lastSession.TryRenameAssetPath(m_Barn, m_Shed));
            fs::rename(m_House, m_Barn);
            ASSERT_TRUE(lastSession.TryRenameAssetPath(m_House, m_Barn));
            lastSession.Shutdown();
        }
        const std::string beforeTheCrash = ReadText(database);
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
        ASSERT_NO_FATAL_FAILURE(OpenAndAutosave(m_Barn, m_Barn));
        const AssetRegistry& registry = Assets().GetRegistry();
        const GUID guidOfBarn = registry.GetDerivedAssetGUID(m_Barn);
        ASSERT_EQ(Editor::SceneBackupFolderFor(m_Barn).filename(), guidOfBarn.ToString()) << "control";

        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Other));
        std::ofstream(database, std::ios::binary) << beforeTheCrash;
        ASSERT_TRUE(fs::remove(m_Barn));
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
        AssetMetadata listed;
        std::error_code ec;
        ASSERT_TRUE(registry.TryGetAssetMetadata(guidOfBarn, listed)) << "control";
        ASSERT_TRUE(fs::equivalent(listed.Path, m_Shed, ec)) << "control: it leads to " << listed.Path.Shown();
    }

    static bool HasDoor(const Editor::SceneRecoveryScan& scan)
    {
        return ReadText(scan.BackupScenePath).find("Door") != std::string::npos;
    }

    // `house`, the scene that began as House, is offered the backup with "Door", and `barn` that of the second scene.
    static void ExpectABackupEach(const fs::path& house, const fs::path& barn, const char* when)
    {
        SCOPED_TRACE(when);
        const Editor::SceneRecoveryScan houseScan = Editor::ScanForSceneRecovery(house);
        const Editor::SceneRecoveryScan barnScan = Editor::ScanForSceneRecovery(barn);
        EXPECT_TRUE(houseScan.BackupSceneUsable) << house << " is offered no backup";
        EXPECT_TRUE(barnScan.BackupSceneUsable) << barn << " is offered no backup";
        EXPECT_TRUE(HasDoor(houseScan)) << house << " is offered the backup of another scene";
        EXPECT_FALSE(HasDoor(barnScan)) << barn << " is offered the backup of another scene";
    }

    // The next start after another program wrote a scene at the old name. That scene gets the GUID that the renamed
    // scene had before.
    void StartTheProjectAgainWithANewHouse()
    {
        std::ofstream(m_House, std::ios::binary) << m_SavedHouse;
        ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
        const AssetRegistry& registry = Assets().GetRegistry();
        ASSERT_FALSE(registry.GetAssetGUID(m_House).IsNull());
        ASSERT_EQ(registry.GetAssetGUID(m_House), registry.GetDerivedAssetGUID(m_House));
    }

    // Opens a scene, or its backup, with a change and makes an autosave.
    static void OpenAndAutosave(const fs::path& scene, const fs::path& content)
    {
        ECS::World world;
        Editor::SceneDocumentManager document;
        document.SetWorld(&world);
        ASSERT_TRUE(content == scene ? document.OpenSceneReplace(scene) : document.OpenSceneRecovered(content, scene));
        if (content != scene)
            EXPECT_TRUE(Editor::ScanForSceneRecovery(scene).BackupSceneUsable) << "a crash after the Restore loses it";
        document.MarkDirty();
        EXPECT_EQ(document.SaveBackupCopy(), Editor::SceneBackupWrite::Written) << scene;
    }

    // The new House opens, closes and autosaves.
    void OpenCloseAndAutosaveTheNewHouse()
    {
        EXPECT_FALSE(Editor::ScanForSceneRecovery(m_House).RecoveryPending()) << "the new scene gets the backup";
        Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(m_House));
        ASSERT_NO_FATAL_FAILURE(OpenAndAutosave(m_House, m_House));
    }

    // After the new House, the renamed scene is offered its backup with "Door" and can write the next one, also when
    // the autosave stages terrain first.
    void ExpectTheNewHouseLeavesTheBackupOf(const fs::path& renamed)
    {
        ASSERT_NO_FATAL_FAILURE(OpenCloseAndAutosaveTheNewHouse());
        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(renamed);
        ASSERT_TRUE(scan.BackupSceneUsable) << "the renamed scene lost its backup";
        EXPECT_NE(ReadText(scan.BackupScenePath).find("Door"), std::string::npos);
        const Editor::StagedZonePayload terrain{GUID::Generate(), renamed.parent_path() / "Ground.tzone"};
        ASSERT_TRUE(Editor::RecordStagedZonePayloads(renamed, std::span(&terrain, 1)));
        ASSERT_NO_FATAL_FAILURE(OpenAndAutosave(renamed, scan.BackupScenePath));
        EXPECT_NE(Editor::ScanForSceneRecovery(renamed).Folder, Editor::ScanForSceneRecovery(m_House).Folder);
    }

    // The backup of `name` is offered as one whose scene is not in the project.
    static void ExpectAnOrphanBackup(const std::string& name, bool withDoor)
    {
        const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
        ASSERT_EQ(orphans.size(), 1u);
        EXPECT_EQ(orphans.front().RecordedScenePath, "Assets/Levels/" + name);
        EXPECT_EQ(HasDoor(orphans.front().Scan), withDoor);
    }

    // True when a quit without an answer about the unsaved changes logs a line with `text`.
    static bool LogsAtQuit(Editor::SceneEditorController& controller, std::string_view text)
    {
        std::vector<std::string> lines;
        {
            const TestLog::ScopedLogCapture capture(&lines);
            controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
        }
        return std::ranges::any_of(lines,
                                   [text](const std::string& line) { return line.find(text) != std::string::npos; });
    }

    void Add(const char* name)
    {
        m_World.Create(Components::MakeName(name));
        m_Document.MarkDirty();
    }

    static std::string ReadText(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    // House.scene is deleted, and the Assets panel gives its name to Barn.scene, a scene with "Window".
    std::unique_ptr<Editor::RenameAssetCommand> MoveBarnOverTheDeletedHouse()
    {
        ECS::World world;
        Editor::SceneDocumentManager barn;
        barn.SetWorld(&world);
        world.Create(Components::MakeName("Window"));
        EXPECT_TRUE(barn.SaveAs(m_Barn));
        EXPECT_TRUE(fs::remove(m_House));
        auto rename = std::make_unique<Editor::RenameAssetCommand>(Editor::PlanAssetRename(m_Barn, "House"), &Assets(),
                                                                   nullptr);
        rename->Do();
        EXPECT_NE(ReadText(m_House).find("Window"), std::string::npos) << "the test did not move the scene";
        return rename;
    }

    static void WriteText(const fs::path& path, std::string_view text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
    }

    // House.scene as a person writes it, opened in the document: a comment, a material of its own without an identity,
    // and a material of Shared/Paints.scene.
    void OpenAHandWrittenHouse()
    {
        WriteText(m_House.parent_path() / "Shared" / "Paints.scene",
                  "[scene name=\"Paints\" version=1]\n\n"
                  "[embed id=\"blue_paint\" type=\"Material\"]\nroughness = 0.75\n");
        WriteText(m_House, "[scene name=\"House\" version=1]\n\n"
                           "; the paints of all houses\n[include path=\"Shared/Paints.scene\"]\n\n"
                           "[embed id=\"red_paint\" type=\"Material\"]\nroughness = 0.25\n\n"
                           "[entity id=\"lamp\"]\nMeshRenderer.material = #red_paint\n\n"
                           "[entity id=\"wall\"]\nMeshRenderer.material = #blue_paint\n");
        ASSERT_TRUE(m_Document.OpenSceneReplace(m_House));
    }

    // `file` has what the hand-written House.scene has beside its objects, and its objects still name the materials.
    static void ExpectTheLinesOfHouse(const fs::path& file, std::string_view includePath = "Shared/Paints.scene")
    {
        const std::string text = ReadText(file);
        for (const std::string& line :
             {std::string("; the paints of all houses\n"), std::format("[include path=\"{}\"]\n", includePath),
              std::string("[embed id=\"red_paint\" type=\"Material\""), std::string("roughness = 0.25\n"),
              std::string("MeshRenderer.material = #red_paint\n"),
              std::string("MeshRenderer.material = #blue_paint\n")})
            EXPECT_NE(text.find(line), std::string::npos) << line << "is not in\n" << text;
        EXPECT_EQ(text.find("hay"), std::string::npos) << "a line of Barn is in\n" << text;
    }

    // Barn.scene is at the path of House.scene, with a material of its own.
    void PutABarnWithAMaterialOverTheDeletedHouse()
    {
        MoveBarnOverTheDeletedHouse();
        std::ofstream(m_House, std::ios::binary | std::ios::app)
            << "\n; the hay is dry\n[embed id=\"hay\" type=\"Material\"]\nroughness = 1\n";
    }

    fs::path Database() const { return m_Project / "AssetDatabase.assetdb"; }

    // A row of the asset database that another person changed: the scene `From` in Levels has the name `To` there. An
    // empty `To` deletes the scene.
    struct ChangedRow
    {
        std::string From;
        std::string To;
    };

    // The asset database with these rows, which change at the same time. `isNewHouse` adds a new scene House.
    std::string DatabaseWith(const std::vector<ChangedRow>& changes, bool isNewHouse = false) const
    {
        EXPECT_TRUE(Assets().GetRegistry().SaveToFile({}));
        const auto pathOf = [](const std::string& name) { return "Levels/" + name + ".scene"; };
        std::istringstream file(ReadText(Database()));
        std::string rows;
        size_t changed = 0;
        for (std::string line; std::getline(file, line);)
        {
            if (isNewHouse && line.find(pathOf("House")) != std::string::npos)
            {
                std::string added = line;
                const std::string guid = Assets().GetRegistry().GetAssetGUID(m_House).ToString();
                const size_t at = added.find(guid);
                EXPECT_NE(at, std::string::npos) << line;
                rows += added.replace(at == std::string::npos ? 0 : at, guid.size(), GUID::Generate().ToString()) + "\n";
            }
            const auto change = std::ranges::find_if(changes, [&](const ChangedRow& row)
                                                     { return line.find(pathOf(row.From)) != std::string::npos; });
            if (change != changes.end())
            {
                ++changed;
                if (change->To.empty())
                    continue;
                line.replace(line.find(pathOf(change->From)), pathOf(change->From).size(), pathOf(change->To));
            }
            rows += line + "\n";
        }
        EXPECT_GE(changed, changes.size()) << rows;
        return rows;
    }

    // The file watcher reports some other file, and the editor reads the asset database before it.
    void ReportAnotherFile() const { Assets().UnregisterAssetPath(m_Project / "Assets" / "Other.png"); }

    // Git wrote the file, and the file watcher reports it.
    static void WriteAndReport(const fs::path& path, std::string_view text)
    {
        WriteText(path, text);
        ASSERT_TRUE(Assets().GetRegistry().IsAssetRegistered(path)
                    || Assets().GetRegistry().RegisterAssetByPath(path).IsOk());
    }

    // Another program copies Barn over House.scene. The editor hears of no rename.
    void CopyABarnWithAMaterialOverHouse()
    {
        WriteText(m_House, "[scene name=\"Barn\" version=1]\n\n"
                           "; the hay is dry\n[embed id=\"hay\" type=\"Material\"]\nroughness = 1\n\n"
                           "[entity id=\"lamp\"]\nMeshRenderer.material = #hay\n");
    }

    // The next save writes "Door" into `moved`, and no scene is at the old path.
    void ExpectTheSaveGoesTo(const fs::path& moved)
    {
        ASSERT_TRUE(fs::exists(moved)) << "the test did not move the scene";
        EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(moved));
        ASSERT_TRUE(m_Document.Save());
        EXPECT_FALSE(fs::exists(m_House)) << "the save wrote the old name again";
        EXPECT_NE(ReadText(moved).find("Door"), std::string::npos) << "the scene at its new place lacks the change";
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_scene_move")};
    const fs::path m_Project = m_Folder.Path() / "Project";
    const fs::path m_Other = m_Folder.Path() / "Other";
    const fs::path m_House = m_Project / "Assets" / "Levels" / "House.scene";
    const fs::path m_Barn = m_Project / "Assets" / "Levels" / "Barn.scene";
    const fs::path m_Shed = m_Project / "Assets" / "Levels" / "Shed.scene";
    std::string m_SavedHouse;
    EditorTesting::ScopedProjectSource m_Source;
    ECS::World m_World;
    Editor::SceneDocumentManager m_Document;
};

TEST_F(SceneFileMoveTests, ASaveAfterARenameInTheAssetsPanelWritesTheRenamedScene)
{
    Editor::RenameAssetCommand rename(Editor::PlanAssetRename(m_House, "Barn"), &Assets(), {});
    rename.Do();
    ExpectTheSaveGoesTo(m_Barn);

    rename.Undo();
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_House));
}

TEST_F(SceneFileMoveTests, ASaveAfterTheFolderAboveIsRenamedWritesTheSceneInTheFolder)
{
    Editor::RenameAssetCommand rename(Editor::PlanAssetRename(m_House.parent_path(), "Places"), &Assets(), {});
    rename.Do();
    ExpectTheSaveGoesTo(m_Project / "Assets" / "Places" / "House.scene");
}

TEST_F(SceneFileMoveTests, ASaveAfterAMoveToAnotherFolderWritesTheMovedScene)
{
    const fs::path moved = m_Project / "Assets" / "House.scene";
    fs::rename(m_House, moved);
    ASSERT_TRUE(Assets().RenameAssetPath(m_House, moved));
    ExpectTheSaveGoesTo(moved);
}

// The file watcher reports a rename by another program on a thread of its own.
TEST_F(SceneFileMoveTests, ASaveAfterARenameOutsideTheEditorWritesTheRenamedScene)
{
    fs::rename(m_House, m_Barn);
    std::thread watcher([this] { EXPECT_TRUE(Assets().RenameAssetPath(m_House, m_Barn)); });
    watcher.join();
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_House)) << "the document moved on the other thread";
    m_Document.FollowMovedFiles();
    ExpectTheSaveGoesTo(m_Barn);
}

// An update by version control renames the scene. Git removes the old file, writes the asset database, and writes the new
// file after that. The removal is reported when the asset database is there.
TEST_F(SceneFileMoveTests, ASaveAfterAnUpdateByVersionControlWritesTheRenamedScene)
{
    const std::string rows = DatabaseWith({{"House", "Barn"}});
    ASSERT_TRUE(fs::remove(m_House));
    WriteText(Database(), rows);
    Assets().UnregisterAssetPath(m_House);
    ASSERT_NO_FATAL_FAILURE(WriteAndReport(m_Barn, m_SavedHouse));
    ExpectTheSaveGoesTo(m_Barn);
}

// An update of many files: the removal is reported long before git writes the asset database.
TEST_F(SceneFileMoveTests, ASaveAfterALongUpdateByVersionControlWritesTheRenamedScene)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::string rows = DatabaseWith({{"House", "Barn"}});
    ASSERT_TRUE(fs::remove(m_House));
    Assets().UnregisterAssetPath(m_House);
    EXPECT_FALSE(m_Document.Save()) << "the save asks nobody before it writes the old name again";
    ASSERT_TRUE(m_Document.GetLastSaveFailure().has_value()) << "the user gets no word";
    EXPECT_NE(m_Document.GetLastSaveFailure()->find("deleted or moved"), std::string::npos)
        << *m_Document.GetLastSaveFailure();

    WriteText(Database(), rows);
    ReportAnotherFile();
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Barn));
    EXPECT_FALSE(m_Document.Save()) << "git has not written the new file yet";
    ASSERT_NO_FATAL_FAILURE(WriteAndReport(m_Barn, m_SavedHouse));
    EXPECT_TRUE(HasDoor(Editor::ScanForSceneRecovery(m_Barn))) << "the backup stays behind";
    ExpectTheSaveGoesTo(m_Barn);
}

// Another person renamed House to Barn and made a new House. The old House is still there when git writes the asset
// database, because git replaces it later.
TEST_F(SceneFileMoveTests, ASaveAfterAnUpdateThatBringsANewSceneAtTheOldNameLeavesThatScene)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    WriteText(Database(), DatabaseWith({{"House", "Barn"}}, /*isNewHouse*/ true));
    ReportAnotherFile();
    const std::string newHouse = "[scene name=\"House\" version=1]\n";
    ASSERT_NO_FATAL_FAILURE(WriteAndReport(m_House, newHouse));
    ASSERT_NO_FATAL_FAILURE(WriteAndReport(m_Barn, m_SavedHouse));

    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Barn));
    EXPECT_TRUE(HasDoor(Editor::ScanForSceneRecovery(m_Barn))) << "the backup stays behind";
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_House).RecoveryPending()) << "the new scene is offered it";
    ASSERT_TRUE(m_Document.Save()) << m_Document.GetLastSaveFailure().value_or("");
    EXPECT_EQ(ReadText(m_House), newHouse) << "the save wrote over the new scene";
    EXPECT_NE(ReadText(m_Barn).find("Door"), std::string::npos);
}

// Two editors have the project open, one with each scene. Both scenes have a backup, and each editor reports the update.
TEST_F(SceneFileMoveTests, TwoScenesThatAnUpdateGivesTheNameOfEachOtherKeepTheirChangesAndBackups)
{
    ASSERT_NO_FATAL_FAILURE(BackUpHouseAndBarn());
    ECS::World otherWorld;
    Editor::SceneDocumentManager otherEditor;
    otherEditor.SetWorld(&otherWorld);
    ASSERT_TRUE(otherEditor.OpenSceneReplace(m_Barn));
    WriteText(Database(), DatabaseWith({{"House", "Barn"}, {"Barn", "House"}}));
    ReportAnotherFile();

    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Barn));
    EXPECT_EQ(otherEditor.GetScenePath(), std::optional<fs::path>(m_House));
    ExpectABackupEach(m_Barn, m_House, "after both reports");
    const std::string barn = "[scene name=\"Barn\" version=1]\n";
    ASSERT_NO_FATAL_FAILURE(WriteAndReport(m_House, barn));
    ASSERT_NO_FATAL_FAILURE(WriteAndReport(m_Barn, m_SavedHouse));
    ASSERT_TRUE(m_Document.Save()) << m_Document.GetLastSaveFailure().value_or("");
    EXPECT_EQ(ReadText(m_House), barn) << "the save wrote over the other scene";
    EXPECT_NE(ReadText(m_Barn).find("Door"), std::string::npos);
}

// The asset database comes after the checks of a save. The checks were for House, so the save ends there, and the text
// that the update gave Barn stays.
TEST_F(SceneFileMoveTests, AnUpdateDuringASaveIsFollowedAfterTheSave)
{
    const std::string rows = DatabaseWith({{"House", "Barn"}});
    const std::string barn = m_SavedHouse + "\n; another person changed this scene\n";
    m_Document.SetHierarchyUiCaptureForSave(
        [&]
        {
            WriteText(Database(), rows);
            WriteText(m_Barn, barn);
            ReportAnotherFile();
            return Scene::SceneHierarchyUi{};
        });
    EXPECT_TRUE(m_Document.Save()) << m_Document.GetLastSaveFailure().value_or("");
    m_Document.SetHierarchyUiCaptureForSave(nullptr);
    EXPECT_EQ(ReadText(m_Barn), barn) << "the save wrote over the version of the update without a question";

    m_Document.FollowMovedFiles();
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Barn));
    EXPECT_FALSE(m_Document.Save()) << "the scene has another text than the document";
}

// An update deletes House and gives its name to Barn. The person did not make this rename, so a notice tells of it.
TEST_F(SceneFileMoveTests, ANoticeTellsThatAnUpdatePutAnotherSceneAtThePathOfTheOpenOne)
{
    const std::string barn = "[scene name=\"Barn\" version=1]\n";
    ASSERT_NO_FATAL_FAILURE(WriteAndReport(m_Barn, barn));
    const ScopedEditorUserDataRoot userData{m_Folder.Path() / "UserData"}; // the recent scenes
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root{"TestRoot"};
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    ASSERT_TRUE(controller.GetDocument()->OpenSceneReplace(m_House));
    const Editor::TestStubs::RecordedStandingNotice& notice = Editor::TestStubs::ChangedSceneFileNotice();
    controller.Update(nullptr);
    ASSERT_TRUE(notice.Text.empty()) << notice.Text;

    const std::string rows = DatabaseWith({{"House", ""}, {"Barn", "House"}});
    ASSERT_TRUE(fs::remove(m_House));
    ASSERT_TRUE(fs::remove(m_Barn));
    WriteText(Database(), rows);
    ReportAnotherFile();
    WriteText(m_House, barn);
    controller.Update(nullptr);
    EXPECT_NE(notice.Text.find("Barn.scene\" was renamed to"), std::string::npos) << notice.Text;
    EXPECT_FALSE(notice.Second.Label.empty()) << "no way to open the scene that is there now";
    EXPECT_EQ(controller.GetDocument()->FindSceneThatSaveReplaces(), std::optional<fs::path>(m_Barn));
}

// A program that keeps a copy before it writes: it renames the scene, then writes a new file with the old name.
TEST_F(SceneFileMoveTests, ARenameThatLeavesANewFileAtTheOldNameKeepsTheDocumentThere)
{
    const std::string saved = ReadText(m_House);
    fs::rename(m_House, m_Barn);
    std::ofstream(m_House, std::ios::binary) << saved;
    ASSERT_TRUE(Assets().RenameAssetPath(m_House, m_Barn));
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_House));
}

TEST_F(SceneFileMoveTests, ASaveAfterAnotherSceneHadThePathForAWhileLeavesThatScene)
{
    MoveBarnOverTheDeletedHouse()->Undo();
    ASSERT_NE(ReadText(m_Barn).find("Window"), std::string::npos) << "control: the undo did not move the scene back";
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_House));

    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway)); // the file of House is gone
    EXPECT_NE(ReadText(m_Barn).find("Window"), std::string::npos) << "the save wrote House over Barn";
    EXPECT_NE(ReadText(m_House).find("Door"), std::string::npos);
}

// A change of the letter case only leaves the other scene at the path of the document.
TEST_F(SceneFileMoveTests, ASaveAfterTheOtherSceneChangedItsLetterCaseLeavesThatScene)
{
    MoveBarnOverTheDeletedHouse();
    const fs::path lowerCase = m_House.parent_path() / "house.scene";
    Editor::RenameAssetCommand(Editor::PlanAssetRename(m_House, "house"), &Assets(), nullptr).Do();
    Editor::RenameAssetCommand(Editor::PlanAssetRename(lowerCase, "Barn"), &Assets(), nullptr).Do();
    ASSERT_NE(ReadText(m_Barn).find("Window"), std::string::npos) << "control: the scene did not move back";

    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway)); // the file of House is gone
    EXPECT_NE(ReadText(m_Barn).find("Window"), std::string::npos) << "the save wrote House over Barn";
}

// A program keeps the last version of Barn at the path of House, and writes a new Barn.
TEST_F(SceneFileMoveTests, ASaveAsksBeforeItReplacesACopyOfAnotherSceneAtItsPath)
{
    const std::string barn = "[scene name=\"Barn\" version=1]\n";
    WriteText(m_Barn, barn);
    ASSERT_TRUE(Assets().GetRegistry().RegisterAssetByPath(m_Barn).IsOk());
    ASSERT_TRUE(fs::remove(m_House));
    fs::rename(m_Barn, m_House);
    WriteText(m_Barn, barn);
    ASSERT_TRUE(Assets().RenameAssetPath(m_Barn, m_House));

    EXPECT_EQ(m_Document.FindSceneThatSaveReplaces(), std::optional<fs::path>(m_Barn));
    EXPECT_FALSE(m_Document.Save());
    EXPECT_EQ(ReadText(m_House), barn) << "the save wrote House over the copy of Barn";
}

TEST_F(SceneFileMoveTests, ASaveReplacesAnotherSceneOnlyWhenTheCallerSaysSo)
{
    MoveBarnOverTheDeletedHouse();
    EXPECT_EQ(m_Document.FindSceneThatSaveReplaces(), std::optional<fs::path>(m_Barn));
    EXPECT_FALSE(m_Document.Save());
    EXPECT_NE(ReadText(m_House).find("Window"), std::string::npos) << "the save wrote House over Barn";
    ASSERT_TRUE(m_Document.GetLastSaveFailure().has_value()) << "the user gets no word";
    EXPECT_NE(m_Document.GetLastSaveFailure()->find("Barn.scene"), std::string::npos);

    EXPECT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    EXPECT_NE(ReadText(m_House).find("Door"), std::string::npos);
    EXPECT_TRUE(m_Document.Save()) << "the file is now the one of the document";
}

TEST_F(SceneFileMoveTests, ASaveNamesNoOtherSceneThatIsNotThereAnyMore)
{
    MoveBarnOverTheDeletedHouse();
    ASSERT_TRUE(fs::remove(m_House));
    EXPECT_FALSE(m_Document.FindSceneThatSaveReplaces().has_value());
    EXPECT_TRUE(m_Document.FindWhatSaveReplaces(m_House).IsMissingFileOnly());
    EXPECT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
}

TEST_F(SceneFileMoveTests, ASaveAfterAnotherSceneIsOpenedAsksNothing)
{
    MoveBarnOverTheDeletedHouse();
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_House));
    EXPECT_TRUE(m_Document.Save()) << "the document holds the scene at its path";
}

// The document with the content of House is in the editor's window.
class SceneFileMoveQuestionTests : public SceneFileMoveTests
{
protected:
    void SetUp() override
    {
        SceneFileMoveTests::SetUp();
        ASSERT_TRUE(m_Document.Save());
        m_Controller.AttachToRoot(m_Root, m_EditorWorld, m_Notifications, nullptr);
        ASSERT_TRUE(m_Controller.GetDocument()->OpenSceneReplace(m_House));
        m_Rename = MoveBarnOverTheDeletedHouse();
        m_Controller.GetDocument()->MarkDirty();
    }

    bool IsBarnAtThePathOfHouse() const { return ReadText(m_House).find("Window") != std::string::npos; }

    const ScopedEditorUserDataRoot m_UserData{m_Folder.Path() / "UserData"}; // the recent scenes
    ECS::World m_EditorWorld;
    Editor::EditorChangeNotifications m_Notifications;
    UIElement m_Root{"TestRoot"};
    Editor::SceneEditorController m_Controller;
    std::unique_ptr<Editor::RenameAssetCommand> m_Rename;
};

TEST_F(SceneFileMoveQuestionTests, ASaveAsksBeforeItReplacesAnotherScene)
{
    m_Controller.RequestSaveScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_TRUE(IsBarnAtThePathOfHouse()) << "Cancel wrote the file";

    // Enter chooses the same button as "save".
    m_Controller.RequestSaveScene();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_TRUE(IsBarnAtThePathOfHouse()) << "Save As wrote the file";

    m_Controller.RequestSaveScene();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty());
    EXPECT_FALSE(IsBarnAtThePathOfHouse()) << "Replace wrote nothing";
    EXPECT_FALSE(m_Controller.IsSceneDirty());
}

TEST_F(SceneFileMoveQuestionTests, ASaveOfANewSceneAsksForItsFileOnly)
{
    m_Controller.GetDocument()->NewSceneUntitled(nullptr);
    m_Controller.GetDocument()->MarkDirty();
    m_Controller.RequestSaveScene();
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    EXPECT_TRUE(IsBarnAtThePathOfHouse());
}

// Keeps the folder of a backup from a move for the scope. Windows: a program has a file in it open. Other platforms:
// the folder above takes no change.
class ScopedBackupThatDoesNotMove
{
public:
    explicit ScopedBackupThatDoesNotMove(const fs::path& backup)
        : m_Open(backup), m_Folders(backup.parent_path().parent_path())
    {
        fs::permissions(m_Folders, fs::perms::owner_write, fs::perm_options::remove);
    }
    ~ScopedBackupThatDoesNotMove()
    {
        std::error_code ignored;
        fs::permissions(m_Folders, fs::perms::owner_write, fs::perm_options::add, ignored);
    }
    ScopedBackupThatDoesNotMove(const ScopedBackupThatDoesNotMove&) = delete;
    ScopedBackupThatDoesNotMove& operator=(const ScopedBackupThatDoesNotMove&) = delete;

private:
    std::ifstream m_Open;
    fs::path m_Folders;
};

TEST_F(SceneFileMoveTests, ABackupThatDoesNotMoveAsideAtARenameSaysThatAnotherSceneHasItsPath)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const fs::path backup = Editor::SceneBackupPathFor(m_House);
    {
        const ScopedBackupThatDoesNotMove stays(backup);
        const auto rename = MoveBarnOverTheDeletedHouse();
        m_Document.FollowMovedFiles();
    }
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_House);
    EXPECT_EQ(scan.Folder, backup.parent_path());
    EXPECT_EQ(scan.AnotherSceneAtPath, std::optional(true)) << "Barn gets the folder, and its autosave writes there";
    EXPECT_NE(ReadText(backup).find("Door"), std::string::npos);
}

// The backup of House moves aside with the rename, so the next tick writes one that says who has the path.
TEST_F(SceneFileMoveTests, TheChangesOfASceneWhosePathAnotherSceneTookAreWrittenAtTheNextTick)
{
    const auto tick = [this] { return m_Document.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged); };
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::Written);
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);
    const auto rename = MoveBarnOverTheDeletedHouse();

    EXPECT_EQ(tick(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_House);
    EXPECT_EQ(scan.AnotherSceneAtPath, std::optional(true));
    EXPECT_TRUE(HasDoor(scan));
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);
}

// The start kept the backup of House, and nobody answered.
TEST_F(SceneFileMoveTests, AKeptBackupThatDoesNotMoveAsideAtARenameIsNotOfferedForTheOtherScene)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_House)));
    ASSERT_EQ(Editor::ScanKeptSceneBackups(m_House).size(), 1u);
    const fs::path kept = Editor::ScanKeptSceneBackups(m_House).front().BackupScenePath;
    {
        const ScopedBackupThatDoesNotMove stays(kept);
        const auto rename = MoveBarnOverTheDeletedHouse();
        m_Document.FollowMovedFiles();
    }
    EXPECT_NE(ReadText(kept).find("Door"), std::string::npos) << "control: the folder moved";
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_House).empty()) << "Barn is offered the changes of House";

    Editor::MoveReplacedSceneBackupsAside(m_House); // the next open of the path
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ true);
}

// The editor crashed after an autosave. In the next session, a person opens the file at the path of House: it is Barn.
class SceneFileMoveNextSessionTests : public SceneFileMoveQuestionTests
{
protected:
    void SetUp() override
    {
        SceneFileMoveQuestionTests::SetUp();
        ASSERT_EQ(m_Controller.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
        m_Next.AttachToRoot(m_NextRoot, m_NextWorld, m_NextNotifications, nullptr);
    }

    void OpenHouse()
    {
        m_Next.RequestOpenScene(m_House, /*additive*/ false);
        m_Next.Update(nullptr);
        ASSERT_EQ(m_Next.GetActiveScenePath(), std::optional<fs::path>(m_House));
    }

    // The scene in the window has what the file at the path has, so a save of it keeps Barn.
    void ExpectTheOpenSceneIsBarn()
    {
        m_Next.GetDocument()->MarkDirty();
        ASSERT_TRUE(m_Next.GetDocument()->Save());
        EXPECT_NE(ReadText(m_House).find("Window"), std::string::npos) << "Barn is lost";
        EXPECT_EQ(ReadText(m_House).find("Door"), std::string::npos) << "House is written over Barn";
    }

    ECS::World m_NextWorld;
    Editor::EditorChangeNotifications m_NextNotifications;
    UIElement m_NextRoot{"NextRoot"};
    Editor::SceneEditorController m_Next;
};

TEST_F(SceneFileMoveNextSessionTests, TheChangesOfASceneWhosePathAnotherSceneTookGoToAFileOfTheirOwn)
{
    ASSERT_NO_FATAL_FAILURE(OpenHouse());
    ASSERT_EQ(m_Next.GetActiveModalKind(), "restoreBackup") << "the changes are not offered in this session";
    ASSERT_NO_FATAL_FAILURE(ExpectTheOpenSceneIsBarn());
    ASSERT_TRUE(m_Next.RespondToActiveModal("restore", nullptr));
    EXPECT_NE(ReadText(m_House.parent_path() / "House (Recovered).scene").find("Door"), std::string::npos);
    ExpectTheOpenSceneIsBarn();
}

TEST_F(SceneFileMoveNextSessionTests, ABackupThatDoesNotMoveAsideIsNotOfferedForTheOtherSceneAndStays)
{
    const fs::path backup = Editor::SceneBackupPathFor(m_House);
    {
        const ScopedBackupThatDoesNotMove stays(backup);
        ASSERT_NO_FATAL_FAILURE(OpenHouse());
        EXPECT_EQ(m_Next.GetActiveModalKind(), "") << "Barn is offered the changes of House";
        m_Next.GetDocument()->MarkDirty();
        EXPECT_EQ(m_Next.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Failed);
        EXPECT_TRUE(LogsAtQuit(m_Next, "they are lost")) << "the log names the backup of House for the changes of Barn";
        ASSERT_NO_FATAL_FAILURE(ExpectTheOpenSceneIsBarn());
        m_Next.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
    EXPECT_NE(ReadText(backup).find("Door"), std::string::npos) << "the changes of House are lost";
}

TEST_F(SceneFileMoveNextSessionTests, AnAutosaveOfTheOtherSceneKeepsTheBackupThatDidNotMoveAtItsOpen)
{
    {
        const ScopedBackupThatDoesNotMove stays(Editor::SceneBackupPathFor(m_House));
        ASSERT_NO_FATAL_FAILURE(OpenHouse());
    }
    m_Next.GetDocument()->MarkDirty();
    ASSERT_EQ(m_Next.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ true);
}

// Barn gets its name back before anybody opens the file.
TEST_F(SceneFileMoveNextSessionTests, TheBackupStaysWhenTheOtherSceneLeavesThePathInTheNextSession)
{
    ASSERT_NO_FATAL_FAILURE(Rename(m_House, m_Barn));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Barn).RecoveryPending()) << "Barn is offered the changes of House";
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ true);
}

// A manifest from an editor that did not write who has the path or which scene file the backup is from.
TEST_F(SceneFileMoveNextSessionTests, ABackupThatDoesNotSayWhoHasThePathIsOfferedAndStaysNotKnown)
{
    const fs::path manifest = Editor::SceneBackupFolderFor(m_House) / "Manifest.json";
    const auto takeTheEntryOut = [&manifest]
    {
        nlohmann::json json = nlohmann::json::parse(ReadText(manifest));
        const bool was = json.erase("anotherSceneAtPath") == 1u;
        json.erase("sceneFile");
        WriteText(manifest, json.dump(2));
        return was;
    };
    ASSERT_TRUE(takeTheEntryOut());
    m_Next.RequestOpenScene(m_House, /*additive*/ false);
    m_Next.Update(nullptr);
    ASSERT_EQ(m_Next.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(m_Next.RespondToActiveModal("restore", nullptr));
    m_Next.Update(nullptr);
    m_Next.GetDocument()->MarkDirty();
    ASSERT_EQ(m_Next.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_FALSE(takeTheEntryOut()) << "the backup says something that nobody saw";
}

TEST_F(SceneFileMoveQuestionTests, SaveAnywayReplacesNoSceneThatCameWhileItsQuestionWasOpen)
{
    m_Rename->Undo();
    // Transform does not have the field, so a save loses the line and asks first.
    std::ofstream(m_House, std::ios::binary)
        << "[scene name=\"House\" version=1]\n[entity id=\"lamp\"]\nTransform.noSuchProperty = 7\n";
    ASSERT_TRUE(m_Controller.GetDocument()->OpenSceneReplace(m_House));
    ASSERT_EQ(m_Controller.GetDocument()->CountLinesThatASaveLoses(), 1u);
    m_Controller.RequestSaveScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");

    ASSERT_TRUE(fs::remove(m_House));
    m_Rename->Do();
    ASSERT_TRUE(IsBarnAtThePathOfHouse()) << "the test did not move the scene";
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_TRUE(IsBarnAtThePathOfHouse()) << "the answer to the other question replaced Barn";
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
}

TEST_F(SceneFileMoveQuestionTests, ASaveBeforeAQuitReplacesNoOtherSceneAndSaysWhy)
{
    bool quits = false;
    m_Controller.PromptSaveBefore("quitting", [&quits](bool) { quits = true; }, {});
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_FALSE(quits) << "the changes are lost";
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
    EXPECT_TRUE(IsBarnAtThePathOfHouse());
}

TEST_F(SceneFileMoveQuestionTests, AQuitNamesTheBackupOfTheSceneThatLostItsPath)
{
    ASSERT_EQ(m_Controller.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(LogsAtQuit(m_Controller, "kept the autosave backups of"));
}

TEST_F(SceneFileMoveQuestionTests, ASaveOfAToolReplacesAnotherSceneOnlyWithForce)
{
    std::string error;
    EXPECT_FALSE(m_Controller.SaveActiveScene(&error));
    EXPECT_NE(error.find("Barn.scene"), std::string::npos) << error;
    EXPECT_NE(error.find("force=true"), std::string::npos) << error;
    EXPECT_TRUE(IsBarnAtThePathOfHouse());
    error.clear();
    EXPECT_FALSE(m_Controller.SaveActiveSceneAs(m_House, &error)) << "the same save, with the path in the call";
    EXPECT_NE(error.find("Barn.scene"), std::string::npos) << error;
    EXPECT_TRUE(IsBarnAtThePathOfHouse());
    EXPECT_TRUE(m_Controller.SaveActiveScene(&error, Editor::DegradedSavePolicy::SaveAnyway)) << error;
    EXPECT_FALSE(IsBarnAtThePathOfHouse());
}

TEST_F(SceneFileMoveQuestionTests, ASaveOfAToolToANewPathKeepsTheOtherScene)
{
    const fs::path mill = m_Project / "Assets" / "Levels" / "Mill.scene";
    std::string error;
    EXPECT_TRUE(m_Controller.SaveActiveSceneAs(mill, &error)) << error;
    EXPECT_NE(ReadText(mill).find("Door"), std::string::npos);
    EXPECT_TRUE(IsBarnAtThePathOfHouse());
    EXPECT_TRUE(m_Controller.SaveActiveScene(&error)) << "the next save goes to the new file: " << error;
}

// The autosave ran while the file of Barn was at the path of House.
TEST_F(SceneFileMoveTests, AnAutosaveStaysWithTheOpenSceneWhenAnotherSceneLeavesItsPath)
{
    const std::unique_ptr<Editor::RenameAssetCommand> rename = MoveBarnOverTheDeletedHouse();
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    rename->Undo();
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Barn).RecoveryPending()) << "Barn is offered the changes of House";
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ true);
}

TEST_F(SceneFileMoveTests, ADocumentThatWroteOverTheSceneAtItsPathFollowsThatFile)
{
    const std::unique_ptr<Editor::RenameAssetCommand> rename = MoveBarnOverTheDeletedHouse();
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    rename->Undo();
    ExpectTheSaveGoesTo(m_Barn);
}

TEST_F(SceneFileMoveTests, ADocumentThatOpenedTheSceneAtItsPathFollowsThatFile)
{
    const std::unique_ptr<Editor::RenameAssetCommand> rename = MoveBarnOverTheDeletedHouse();
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_House));
    rename->Undo();
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Barn));
}

TEST_F(SceneFileMoveTests, ADocumentThatWasSavedUnderANewNameFollowsItsNewFile)
{
    const std::unique_ptr<Editor::RenameAssetCommand> rename = MoveBarnOverTheDeletedHouse();
    const fs::path mill = m_Project / "Assets" / "Levels" / "Mill.scene";
    ASSERT_TRUE(m_Document.SaveAs(mill));
    rename->Undo(); // a move of another scene elsewhere
    Editor::RenameAssetCommand(Editor::PlanAssetRename(mill, "Farm"), &Assets(), nullptr).Do();
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Project / "Assets" / "Levels" / "Farm.scene"));
}

TEST_F(SceneFileMoveTests, ASaveAfterTheFileWasDeletedKeepsTheMaterialsTheIncludeAndTheComment)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    ASSERT_TRUE(fs::remove(m_House));
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_House);
}

// Another program broke the header behind the material, so no load reads the file. The open scene is whole, and the
// files that it writes open.
TEST_F(SceneFileMoveTests, AnAutosaveAndASaveOverAFileWithABrokenHeaderWriteFilesThatOpen)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    std::string broken = ReadText(m_House);
    const std::string_view header = "[entity id=\"lamp\"]";
    ASSERT_NE(broken.find(header), std::string::npos);
    WriteText(m_House, broken.erase(broken.find(header) + header.size() - 1, 1));

    m_Document.MarkDirty();
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const fs::path backup = Editor::SceneBackupPathFor(m_House);
    ExpectTheLinesOfHouse(backup);
    EXPECT_EQ(ReadText(backup).find("[entity id=\"lamp\"\n"), std::string::npos) << "a restore cannot open the backup";

    // The user answers the question about the changed file with Replace.
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_House);
    EXPECT_TRUE(m_Document.OpenSceneReplace(m_House)) << "the save wrote the broken header again";
}

// A folder in place of the file is there and cannot be read. The document writes the lines that it holds.
TEST_F(SceneFileMoveTests, ASaveAsFromASceneWhoseFileCannotBeReadKeepsItsLines)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    ASSERT_TRUE(fs::remove(m_House));
    ASSERT_TRUE(fs::create_directory(m_House));
    const fs::path mill = m_House.parent_path() / "Mill.scene";
    ASSERT_TRUE(m_Document.SaveAs(mill));
    ExpectTheLinesOfHouse(mill);
}

// Another scene is at the path of the document. Each file that the document writes has the lines of its own scene.
TEST_F(SceneFileMoveTests, ASaveOverAnotherSceneWritesNoLineOfThatScene)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    ASSERT_NO_FATAL_FAILURE(PutABarnWithAMaterialOverTheDeletedHouse());
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_House);
}

TEST_F(SceneFileMoveTests, AnAutosaveAndASaveAsBesideAnotherSceneWriteNoLineOfThatScene)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    ASSERT_NO_FATAL_FAILURE(PutABarnWithAMaterialOverTheDeletedHouse());
    m_Document.MarkDirty();
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ExpectTheLinesOfHouse(Editor::SceneBackupPathFor(m_House));

    const fs::path mill = m_House.parent_path() / "Mill.scene";
    ASSERT_TRUE(m_Document.SaveAs(mill));
    ExpectTheLinesOfHouse(mill);
    EXPECT_NE(ReadText(m_House).find("hay"), std::string::npos) << "the save changed the other scene";
}

TEST_F(SceneFileMoveTests, AnAutosaveAndASaveOverASceneThatAnotherProgramCopiedThereWriteNoLineOfThatScene)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    CopyABarnWithAMaterialOverHouse();
    m_Document.MarkDirty();
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ExpectTheLinesOfHouse(Editor::SceneBackupPathFor(m_House));

    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_House);
}

// The copy comes after Restore looked at the scene file and before the open. The document holds the lines of the
// backup, and nothing tells it that the file was another one.
TEST_F(SceneFileMoveTests, ASaveAfterARestoreWritesNoLineOfASceneThatAnotherProgramCopiedThere)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    m_Document.MarkDirty();
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    CopyABarnWithAMaterialOverHouse();
    ASSERT_TRUE(m_Document.OpenSceneRecovered(Editor::SceneBackupPathFor(m_House), m_House));
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_House);
}

// After a Save As to another folder, the document keeps the lines as the new file has them. The autosave writes them as
// they are, for the restore of the deleted scene.
TEST_F(SceneFileMoveTests, SavesAfterTheFileOfASaveAsWasDeletedNameTheIncludeFromTheNewFolder)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    const fs::path mill = m_Project / "Assets" / "Mill.scene";
    ASSERT_TRUE(m_Document.SaveAs(mill));
    ExpectTheLinesOfHouse(mill, "Levels/Shared/Paints.scene");
    ASSERT_TRUE(fs::remove(mill));
    m_Document.MarkDirty();
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ExpectTheLinesOfHouse(Editor::SceneBackupPathFor(mill), "Levels/Shared/Paints.scene");
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(mill, "Levels/Shared/Paints.scene");
}

// The new file would include itself, and the materials of the old one would be gone. Primer.scene is an include of the
// include.
TEST_F(SceneFileMoveTests, ASaveAsOverAFileThatTheSceneIncludesIsRefusedAndWritesNothing)
{
    const fs::path shared = m_House.parent_path() / "Shared";
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    WriteText(shared / "Primer.scene", "[scene name=\"Primer\" version=1]\n\n"
                                       "[embed id=\"primer\" type=\"Material\"]\nroughness = 1\n");
    WriteText(shared / "Paints.scene", "[scene name=\"Paints\" version=1]\n\n[include path=\"Primer.scene\"]\n\n"
                                       "[embed id=\"blue_paint\" type=\"Material\"]\nroughness = 0.75\n");
    const auto countFiles = [&]
    { return std::distance(fs::recursive_directory_iterator(m_Project), fs::recursive_directory_iterator()); };
    const auto filesBefore = countFiles();
    for (const char* name : {"Paints.scene", "Primer.scene"})
    {
        SCOPED_TRACE(name);
        const std::string before = ReadText(shared / name);
        EXPECT_FALSE(m_Document.SaveAs(shared / name));
        EXPECT_EQ(ReadText(shared / name), before);
        EXPECT_EQ(m_Document.GetScenePath(), m_House);
        ASSERT_TRUE(m_Document.GetLastSaveFailure());
        EXPECT_NE(m_Document.GetLastSaveFailure()->find(name), std::string::npos) << *m_Document.GetLastSaveFailure();
        EXPECT_NE(m_Document.GetLastSaveFailure()->find("another name"), std::string::npos);
    }
    EXPECT_EQ(countFiles(), filesBefore);

    const fs::path mill = m_House.parent_path() / "Mill.scene";
    ASSERT_TRUE(m_Document.SaveAs(mill));
    ExpectTheLinesOfHouse(mill);
}

// The new file would place itself, or its prefab would include it. Pond.scene is in Town.scene, and Mill.scene came
// into the open scene after the load.
TEST_F(SceneFileMoveTests, ASaveAsOverAFileThatTheSceneReadsIsRefusedAndWritesNothing)
{
    const fs::path levels = m_House.parent_path();
    WriteText(levels / "Pond.scene", "[scene name=\"Pond\" version=1]\n\n[entity id=\"duck\"]\n");
    WriteText(levels / "Town.scene", "[scene name=\"Town\" version=1]\n\n"
                                     "[resource id=\"pond\" path=\"Levels/Pond.scene\"]\n\n[entity id=\"well\"]\n\n"
                                     "[subscene id=\"pond\" source=\"pond\"]\nenabled = true\n");
    WriteText(levels / "Parts.scene", "[scene name=\"Parts\" version=1]\n\n"
                                      "[embed id=\"oak\" type=\"Material\"]\nroughness = 0.5\n");
    WriteText(levels / "Cart.prefab", "[prefab version=1]\n\n[include path=\"Parts.scene\"]\n\n"
                                      "[entity id=\"root\"]\nMeshRenderer.material = #oak\n");
    WriteText(levels / "Mill.scene", "[scene name=\"Mill\" version=1]\n\n[entity id=\"wheel\"]\n");
    WriteText(levels / "Farm.scene", "[scene name=\"Farm\" version=1]\n\n[entity id=\"cow\"]\n");
    WriteText(m_House, "[scene name=\"House\" version=1]\n\n[resource id=\"town\" path=\"Levels/Town.scene\"]\n"
                       "[resource id=\"cart\" path=\"Levels/Cart.prefab\"]\n\n[entity id=\"lamp\"]\n\n"
                       "[prefab id=\"cart\" source=\"cart\"]\n\n"
                       "[subscene id=\"town\" source=\"town\"]\nenabled = true\n");
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_House));
    Components::SceneSubsceneInstance mill;
    std::string_view("Levels/Mill.scene").copy(mill.sourcePath, sizeof(mill.sourcePath) - 1);
    m_World.Create(Components::MakeSceneEntityTag("mill"), mill);
    m_Document.MarkDirty();

    const auto countFiles = [&]
    { return std::distance(fs::recursive_directory_iterator(m_Project), fs::recursive_directory_iterator()); };
    const auto filesBefore = countFiles();
    const std::pair<const char*, std::string_view> useByFile[] = {{"Town.scene", "as a subscene"},
                                                                  {"../Levels/Town.scene", "as a subscene"},
                                                                  {"Pond.scene", "as a subscene"},
                                                                  {"Mill.scene", "as a subscene"},
                                                                  {"Parts.scene", "through 'Cart.prefab'"}};
    for (const auto& [name, use] : useByFile)
    {
        SCOPED_TRACE(name);
        const std::string before = ReadText(levels / name);
        EXPECT_FALSE(m_Document.SaveAs(levels / name));
        EXPECT_EQ(ReadText(levels / name), before);
        EXPECT_EQ(m_Document.GetScenePath(), m_House);
        ASSERT_TRUE(m_Document.GetLastSaveFailure());
        EXPECT_NE(m_Document.GetLastSaveFailure()->find(use), std::string::npos) << *m_Document.GetLastSaveFailure();
    }
    EXPECT_EQ(countFiles(), filesBefore);

    // The open scene does not use Farm.scene.
    ASSERT_TRUE(m_Document.SaveAs(levels / "Farm.scene"));
    const std::string farm = ReadText(levels / "Farm.scene");
    EXPECT_NE(farm.find("[subscene id=\"town\""), std::string::npos) << farm;
    EXPECT_EQ(farm.find("cow"), std::string::npos) << farm;
}

// The new scene takes no line of the scene that was open before it, and none of the file that it replaces.
TEST_F(SceneFileMoveTests, ANewSceneSavedOverAnotherSceneTakesNoLineOfThatScene)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    m_Document.NewSceneUntitled(nullptr);
    Add("Window");
    ASSERT_TRUE(m_Document.SaveAs(m_House));
    const std::string saved = ReadText(m_House);
    EXPECT_NE(saved.find("Window"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("paint"), std::string::npos) << saved;
}

// A colleague's change arrives through version control while the scene is open.
TEST_F(SceneFileMoveTests, ASaveKeepsWhatAnotherProgramChangedInTheLinesOfTheScene)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    std::string changed = ReadText(m_House);
    const std::string_view comment = "; the paints of all houses\n";
    changed.insert(changed.find(comment), "; the paints are dry now\n");
    WriteText(m_House, changed);
    EXPECT_FALSE(m_Document.Save()) << "the save did not ask";
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_House);
    EXPECT_NE(ReadText(m_House).find("; the paints are dry now\n"), std::string::npos) << ReadText(m_House);
}

// The header of a copy names the scene that it was copied from until an editor saves it, here the one of a colleague.
TEST_F(SceneFileMoveTests, ASaveKeepsWhatAnotherProgramChangedInTheLinesOfACopiedScene)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    const std::string house = ReadText(m_House);
    for (const std::string_view name : {"House", "Mill"})
    {
        SCOPED_TRACE(name);
        const fs::path mill = m_House.parent_path() / "Mill.scene";
        WriteText(mill, house);
        ASSERT_TRUE(m_Document.OpenSceneReplace(mill));
        WriteText(mill, "; the paints are dry now\n[scene name=\"" + std::string(name) + "\" version=1]\n" +
                            house.substr(house.find('\n') + 1));
        ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
        ExpectTheLinesOfHouse(mill);
        EXPECT_NE(ReadText(mill).find("; the paints are dry now\n"), std::string::npos) << ReadText(mill);
    }
}

// A header without a name does not say that the file is another scene.
TEST_F(SceneFileMoveTests, ASaveKeepsWhatAnotherProgramChangedInTheLinesOfAFileThatNamesNoScene)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    const std::string house = ReadText(m_House);
    const std::string withoutHeader = house.substr(house.find('\n') + 1);
    WriteText(m_House, "; the paints are dry now\n[scene version=1]\n" + withoutHeader);
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_House);
    EXPECT_NE(ReadText(m_House).find("; the paints are dry now\n"), std::string::npos) << ReadText(m_House);

    WriteText(m_House, withoutHeader); // no scene file: it gives no lines
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_House);
}

// Each save writes the name that the file has then, and the document compares the next file with it.
TEST_F(SceneFileMoveTests, ASaveAfterEachOfTwoRenamesKeepsWhatAnotherProgramChangedInTheLines)
{
    ASSERT_NO_FATAL_FAILURE(OpenAHandWrittenHouse());
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_TRUE(m_Document.Save());
    ASSERT_NO_FATAL_FAILURE(Rename(m_Barn, m_Shed));
    WriteText(m_Shed, "; the paints are dry now\n" + ReadText(m_Shed));
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    ExpectTheLinesOfHouse(m_Shed);
    EXPECT_NE(ReadText(m_Shed).find("; the paints are dry now\n"), std::string::npos) << ReadText(m_Shed);
}

TEST_F(SceneFileMoveTests, TheAutosaveAfterARenameIsOfferedByTheNextSession)
{
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable) << "in this session";

    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable) << "in the next session";
}

TEST_F(SceneFileMoveTests, TheAutosaveBeforeARenameIsOfferedByTheNextSession)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable) << "in this session";

    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable) << "in the next session";
}

// The open of a startup scene asks nobody and keeps the backup. A later open offers it, and Restore moves it back.
TEST_F(SceneFileMoveTests, ABackupThatAStartKeepsAfterTheRenameIsOfferedAndMovesBack)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Barn)));

    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Barn);
    ASSERT_EQ(kept.size(), 1u);
    ASSERT_TRUE(Editor::ReturnKeptSceneBackup(kept.front()));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable);
}

TEST_F(SceneFileMoveTests, ABackupThatAStartKeptBeforeTheRenameIsOfferedByTheNextSession)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_House)));
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    EXPECT_EQ(Editor::ScanKeptSceneBackups(m_Barn).size(), 1u);
}

// A new scene at the old name gets the GUID that the renamed scene had, and that GUID names the backup folder.
TEST_F(SceneFileMoveTests, ANewSceneAtTheOldNameGetsNoBackupOfTheRenamedScene)
{
    const GUID houseGuid = Assets().GetRegistry().GetAssetGUID(m_House);
    const std::string saved = ReadText(m_House);
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    Add("Window");
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    std::ofstream(m_House, std::ios::binary) << saved;
    ASSERT_TRUE(Assets().GetRegistry().RegisterAssetByPath(m_House).IsOk());
    ASSERT_EQ(Assets().GetRegistry().GetAssetGUID(m_House), houseGuid) << "the new scene has another GUID";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_House).BackupScenePath.empty()) << "it gets the other scene's backup";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable) << "the renamed scene lost its backup";
}

TEST_F(SceneFileMoveTests, ANewSceneAtTheOldNameLeavesTheBackupFromAfterTheRename)
{
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgainWithANewHouse());
    ExpectTheNewHouseLeavesTheBackupOf(m_Barn);
}

TEST_F(SceneFileMoveTests, ANewSceneAtTheOldNameLeavesTheBackupFromBeforeTheRename)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgainWithANewHouse());
    ExpectTheNewHouseLeavesTheBackupOf(m_Barn);
}

// After a Restore the backup is the only file with the restored changes until a save or the next autosave.
TEST_F(SceneFileMoveTests, ANewSceneAtTheOldNameLeavesTheBackupOfASceneThatIsRenamedAfterItsRestore)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    ASSERT_TRUE(m_Document.OpenSceneRecovered(Editor::SceneBackupPathFor(m_House), m_House));
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Barn));
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgainWithANewHouse());
    ExpectTheNewHouseLeavesTheBackupOf(m_Barn);
}

// The session after the crash renames the scene again while it is not open, so the manifest has the name before that.
TEST_F(SceneFileMoveTests, ANewSceneAtTheOldNameLeavesTheBackupOfASceneThatIsRenamedTwice)
{
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    m_Document.NewSceneUntitled(nullptr);
    ASSERT_NO_FATAL_FAILURE(Rename(m_Barn, m_Shed));
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgainWithANewHouse());
    ExpectTheNewHouseLeavesTheBackupOf(m_Shed);
}

// The scene is renamed while it is not open, so the backup has the old name until the start keeps it for the renamed
// scene. A kept backup can stay for a long time, so the new scene can come many starts later.
TEST_F(SceneFileMoveTests, ANewSceneAtTheOldNameLeavesTheKeptBackupOfTheRenamedScene)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    m_Document.NewSceneUntitled(nullptr);
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Barn)));
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgainWithANewHouse());

    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_House).empty());
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Barn);
    ASSERT_EQ(kept.size(), 1u);
    ASSERT_TRUE(Editor::ReturnKeptSceneBackup(kept.front()));
    ExpectTheNewHouseLeavesTheBackupOf(m_Barn);
}

TEST_F(SceneFileMoveTests, TheBackupOfARenamedSceneThatIsDeletedIsOfferedBesideANewSceneAtTheOldName)
{
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgainWithANewHouse());
    ASSERT_NO_FATAL_FAILURE(OpenCloseAndAutosaveTheNewHouse());
    ASSERT_TRUE(fs::remove(m_Barn));
    ExpectAnOrphanBackup("Barn.scene", /*withDoor*/ true);
}

// A checkout of the version before the rename takes the renamed scene and its row in the asset database away.
TEST_F(SceneFileMoveTests, ACheckoutFromBeforeTheRenameLeavesTheBackupOfTheRenamedScene)
{
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Other));
    ASSERT_TRUE(fs::remove(m_Barn));
    fs::remove(m_Project / "AssetDatabase.assetdb");
    fs::remove_all(m_Project / ".Cache");
    std::ofstream(m_House, std::ios::binary) << m_SavedHouse;
    ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
    ASSERT_TRUE(Assets().GetRegistry().GetAssetGUID(m_Barn).IsNull());

    ASSERT_NO_FATAL_FAILURE(OpenCloseAndAutosaveTheNewHouse());
    ExpectAnOrphanBackup("Barn.scene", /*withDoor*/ true);
}

// At the next start the folder with the GUID of Barn holds the backup of Shed, and the backup of Barn is in the folder
// with the GUID of House.
TEST_F(SceneFileMoveTests, AnAutosaveKeepsTheBackupOfItsSceneAndOfTheSceneThatHadItsNameBefore)
{
    ASSERT_NO_FATAL_FAILURE(RenameBarnToShedAndHouseToBarn());
    ExpectABackupEach(m_Barn, m_Shed, "in this session");
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    ExpectABackupEach(m_Barn, m_Shed, "in the next session");
    ASSERT_NO_FATAL_FAILURE(OpenAndAutosave(m_Barn, Editor::SceneBackupPathFor(m_Barn)));
    ExpectABackupEach(m_Barn, m_Shed, "after an autosave");
}

// After the start the folder with the GUID of each scene holds the backup of the other one.
TEST_F(SceneFileMoveTests, TwoScenesThatSwapTheirNamesKeepABackupEach)
{
    ASSERT_NO_FATAL_FAILURE(BackUpHouseAndBarn());
    m_Document.NewSceneUntitled(nullptr);
    ASSERT_NO_FATAL_FAILURE(Rename(m_Barn, m_Shed));
    ASSERT_NO_FATAL_FAILURE(Rename(m_House, m_Barn));
    ASSERT_NO_FATAL_FAILURE(Rename(m_Shed, m_House));
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    ExpectABackupEach(m_Barn, m_House, "in the next session");
    ASSERT_NO_FATAL_FAILURE(OpenAndAutosave(m_House, Editor::SceneBackupPathFor(m_House)));
    ExpectABackupEach(m_Barn, m_House, "after an autosave");
}

// The file watcher reports both renames before the next frame.
TEST_F(SceneFileMoveTests, TwoRenamesOutsideTheEditorLeaveEachSceneItsBackup)
{
    ASSERT_NO_FATAL_FAILURE(BackUpHouseAndBarn());
    fs::rename(m_Barn, m_Shed);
    fs::rename(m_House, m_Barn);
    std::thread watcher(
        [this]
        {
            EXPECT_TRUE(Assets().RenameAssetPath(m_Barn, m_Shed));
            EXPECT_TRUE(Assets().RenameAssetPath(m_House, m_Barn));
        });
    watcher.join();
    m_Document.FollowMovedFiles();
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Barn));
    ExpectABackupEach(m_Barn, m_Shed, "after the frame");
}

// The editor writes a backup before the frame that follows the rename.
TEST_F(SceneFileMoveTests, AnAutosaveRightAfterARenameOutsideTheEditorWritesTheBackupOfTheRenamedScene)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    Add("Window");
    fs::rename(m_House, m_Barn);
    std::thread watcher([this] { EXPECT_TRUE(Assets().RenameAssetPath(m_House, m_Barn)); });
    watcher.join();
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Barn);
    EXPECT_NE(ReadText(scan.BackupScenePath).find("Window"), std::string::npos) << "the scene is offered older changes";
}

// The open scene closes before an autosave: a clean close deletes the backup of the scene that it closes.
TEST_F(SceneFileMoveTests, ACloseKeepsTheBackupOfASceneThatIsMovedOverTheOpenScene)
{
    ASSERT_NO_FATAL_FAILURE(MoveBarnWithItsBackupOverTheOpenHouse());
    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(m_House));
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ false);
}

TEST_F(SceneFileMoveTests, AnAutosaveKeepsTheBackupOfASceneThatIsMovedOverTheOpenScene)
{
    ASSERT_NO_FATAL_FAILURE(MoveBarnWithItsBackupOverTheOpenHouse());
    Add("Door");
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(HasDoor(Editor::ScanForSceneRecovery(m_House))) << "the open scene has no backup of its own";
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ false);
}

// A start kept the backup of Barn. The next save writes the open scene over Barn.
TEST_F(SceneFileMoveTests, TheOpenSceneGetsNoKeptBackupOfASceneThatIsMovedOverIt)
{
    ASSERT_NO_FATAL_FAILURE(BackUpBarn());
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Barn)));
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_House));
    ASSERT_NO_FATAL_FAILURE(Rename(m_Barn, m_House));
    EXPECT_EQ(Editor::ScanKeptSceneBackups(m_House).size(), 1u) << "the file is still the scene of the backup";
    ASSERT_TRUE(m_Document.Save(Editor::DegradedSavePolicy::SaveAnyway));
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_House).empty()) << "the open scene gets the backup of Barn";
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ false);
}

// The move is undone before a save, so the file is Barn again.
TEST_F(SceneFileMoveTests, AKeptBackupGoesBackWithTheSceneThatWasMovedOverTheOpenScene)
{
    ASSERT_NO_FATAL_FAILURE(BackUpBarn());
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Barn)));
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_House));
    ASSERT_NO_FATAL_FAILURE(Rename(m_Barn, m_House));
    ASSERT_NO_FATAL_FAILURE(Rename(m_House, m_Barn));
    EXPECT_EQ(Editor::ScanKeptSceneBackups(m_Barn).size(), 1u);
    EXPECT_TRUE(Editor::ScanForOrphanSceneBackups().empty()) << "Barn is offered as a scene that is gone";
}

// The document came from House, and then another scene took that path.
TEST_F(SceneFileMoveTests, ASaveAsBackToTheFirstPathGetsNoKeptBackupOfTheSceneThatIsThere)
{
    ASSERT_NO_FATAL_FAILURE(BackUpBarn());
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Barn)));
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_House));
    ASSERT_TRUE(m_Document.SaveAs(m_Shed));
    ASSERT_NO_FATAL_FAILURE(Rename(m_Barn, m_House));
    ASSERT_TRUE(m_Document.SaveAs(m_House));
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_House).empty()) << "the document gets the backup of Barn";
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ false);
}

// The folder still has the GUID from before the rename, for example because a program holds a file in it.
TEST_F(SceneFileMoveTests, ASaveRemovesTheStagedTerrainFromTheFolderThatNoClaimMoved)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const Editor::StagedZonePayload terrain{GUID::Generate(), m_House.parent_path() / "Ground.tzone"};
    ASSERT_TRUE(Editor::RecordStagedZonePayloads(m_House, std::span(&terrain, 1)));
    const fs::path staged = Editor::StagedZonePayloadPathFor(m_House, terrain.Guid, terrain.LivePath);
    std::ofstream(staged, std::ios::binary) << "staged";
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    ASSERT_EQ(Editor::ScanForSceneRecovery(m_Barn).Folder, staged.parent_path());

    Editor::RemoveSupersededStagedPayload(m_Barn, terrain.Guid, terrain.LivePath);
    EXPECT_FALSE(fs::exists(staged)) << "the next open offers terrain from before the save";
}

TEST_F(SceneFileMoveTests, ASceneThatReplacesAnotherOneBringsItsBackupAndLeavesTheOther)
{
    ASSERT_NO_FATAL_FAILURE(BackUpHouseAndBarn());
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Barn);
    EXPECT_TRUE(scan.BackupSceneUsable && HasDoor(scan)) << "the backup of the scene that is there now is not offered";
    ExpectAnOrphanBackup("Barn.scene", /*withDoor*/ false);
}

// The registry leads the name of the deleted scene to the scene that had this name before.
TEST_F(SceneFileMoveTests, TheBackupOfADeletedSceneIsNotOfTheSceneThatHadItsNameBefore)
{
    ASSERT_NO_FATAL_FAILURE(RenameBarnToShedAndHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain(m_Barn));
    EXPECT_FALSE(HasDoor(Editor::ScanForSceneRecovery(m_Shed))) << "Shed is offered the backup of the deleted scene";
    ExpectAnOrphanBackup("Barn.scene", /*withDoor*/ true);
}

TEST_F(SceneFileMoveTests, TheBackupOfASceneThatIsDeletedAfterACrashIsNotOfTheSceneThatHadItsNameBefore)
{
    ASSERT_NO_FATAL_FAILURE(StartAfterTheSceneThatTookTheNameBarnIsLost());
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Shed).RecoveryPending()) << "Shed is offered the backup of Barn";
    ExpectAnOrphanBackup("Barn.scene", /*withDoor*/ false);
}

TEST_F(SceneFileMoveTests, AnAutosaveKeepsTheBackupOfADeletedSceneThatHadTheNameOfTheOpenSceneAfterIt)
{
    ASSERT_NO_FATAL_FAILURE(StartAfterTheSceneThatTookTheNameBarnIsLost());
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_Shed));
    m_Document.MarkDirty();
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ExpectAnOrphanBackup("Barn.scene", /*withDoor*/ false);
}

TEST_F(SceneFileMoveTests, TheBackupOfANewSceneAtTheOldNameThatIsDeletedIsNotOfTheRenamedScene)
{
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgainWithANewHouse());
    ASSERT_NO_FATAL_FAILURE(OpenAndAutosave(m_House, m_House));
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain(m_House));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Barn).RecoveryPending());
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ false);
}

// The registry follows the file, and no editor opens a file of that type as a scene.
TEST_F(SceneFileMoveTests, TheBackupOfASceneThatGetsAnotherFileTypeIsOffered)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    m_Document.NewSceneUntitled(nullptr);
    ASSERT_NO_FATAL_FAILURE(Rename(m_House, m_Project / "Assets" / "Levels" / "House.scene.bak"));
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ true);
}

// The new scene takes the GUID of the open scene, which gets another one without a rename.
TEST_F(SceneFileMoveTests, ANewSceneAtTheOldNameInTheSameSessionLeavesTheBackupOfTheOpenScene)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    std::ofstream(m_House, std::ios::binary) << m_SavedHouse;
    ASSERT_TRUE(Assets().GetRegistry().RegisterAssetByPath(m_House).IsOk());
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_House).RecoveryPending()) << "the new scene gets the backup";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable);
    EXPECT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable) << "after an autosave";
}

// Two editors have the project open, and each one reports the rename.
TEST_F(SceneFileMoveTests, ARenameThatTwoEditorsReportLeavesTheBackupToTheScene)
{
    ECS::World otherWorld;
    Editor::SceneDocumentManager otherEditor;
    otherEditor.SetWorld(&otherWorld);
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupSceneUsable) << "the backup left its scene";
    EXPECT_TRUE(Editor::ScanForOrphanSceneBackups().empty()) << "it is offered as the one of a replaced scene";
}

// A program that keeps a copy before it writes. The scene is not open, and it stays at its name.
TEST_F(SceneFileMoveTests, ARenameThatLeavesANewFileAtTheOldNameKeepsTheBackupThere)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    m_Document.NewSceneUntitled(nullptr);
    fs::rename(m_House, m_Barn);
    std::ofstream(m_House, std::ios::binary) << m_SavedHouse;
    ASSERT_TRUE(Assets().RenameAssetPath(m_House, m_Barn));
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    EXPECT_TRUE(HasDoor(Editor::ScanForSceneRecovery(m_House)));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Barn).BackupScenePath.empty()) << "the copy gets the backup";
}

// The start kept the backup, and the user renames the scene before an answer.
TEST_F(SceneFileMoveTests, ANewSceneAtTheOldNameGetsNoBackupThatAStartKeptBeforeTheRename)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_House)));
    m_Document.NewSceneUntitled(nullptr);
    ASSERT_NO_FATAL_FAILURE(RenameHouseToBarn());
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgainWithANewHouse());
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_House).empty()) << "the new scene gets the backup";
    EXPECT_EQ(Editor::ScanKeptSceneBackups(m_Barn).size(), 1u);
}

// Another program holds the manifest, or its folder takes no change. The rename goes on, and nobody loses a backup.
TEST_F(SceneFileMoveTests, TheBackupWhoseManifestDoesNotGetTheRenameIsOfferedAsOneWithoutAScene)
{
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const fs::path folder = Editor::SceneBackupFolderFor(m_House);
    const std::string before = ReadText(folder / "Manifest.json");
    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        const std::ifstream held(folder / "Manifest.json", std::ios::binary);
        const auto allWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
        fs::permissions(folder, allWrite, fs::perm_options::remove);
        RenameHouseToBarn();
        fs::permissions(folder, fs::perms::owner_write, fs::perm_options::add);
    }
    ASSERT_EQ(ReadText(folder / "Manifest.json"), before) << "control: the manifest got the rename";
    const std::string folderName = folder.filename().string();
    EXPECT_TRUE(std::ranges::any_of(warnings, [&folderName](const std::string& line)
                                    { return line.find(folderName) != std::string::npos; }))
        << "the log does not name the folder";
    EXPECT_EQ(m_Document.GetScenePath(), std::optional<fs::path>(m_Barn));
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ true);
    Add("Window");
    EXPECT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Barn);
    EXPECT_NE(ReadText(scan.BackupScenePath).find("Window"), std::string::npos) << "the scene has no backup of its own";
    ExpectAnOrphanBackup("House.scene", /*withDoor*/ true);
}

// The registry can have no GUID for a scene file until the next start.
TEST_F(SceneFileMoveTests, ABackupFromBeforeTheSceneHadAGuidIsOfferedByTheNextSession)
{
    Assets().UnregisterAssetPath(m_House);
    ASSERT_TRUE(Assets().GetRegistry().GetAssetGUID(m_House).IsNull());
    ASSERT_EQ(m_Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NO_FATAL_FAILURE(StartTheProjectAgain());
    ASSERT_FALSE(Assets().GetRegistry().GetAssetGUID(m_House).IsNull());
    ASSERT_TRUE(Editor::ScanForSceneRecovery(m_House).BackupSceneUsable);
    ASSERT_NO_FATAL_FAILURE(OpenAndAutosave(m_House, Editor::SceneBackupPathFor(m_House)));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_House).BackupSceneUsable) << "after an autosave";
}
} // namespace
