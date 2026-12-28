// The autosave timer writes no backup while the last one still holds the scene, and it writes one after each change,
// also after a change that the document hears nothing of. While the scene is unsaved, a backup is written every ten
// minutes, whatever the signals of a change say.
#include <gtest/gtest.h>

#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDelete.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "EditorChangeNotifications.h"
#include "Scene/SavedContentMark.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "UndoRedo/UndoRedoService.h"

#include "AssetCore/AssetFileContent.h"
#include "Assets/AssetManager.h"
#include "Components/Hierarchy.h"
#include "Components/Markup/Markup.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostParent.h"
#include "Components/SceneLostPrefab.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/ComponentTypeName.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "MarkupECS/MarkupService.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ScopedReadOnlyFile.h"
#include "SplineECS/SplineService.h"
#include "TestTempDir.h"
#include "UI/UIElement.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;
using GameEngine::TestUtils::ScopedReadOnlyFile;

// The default interval of the autosave timer, and the time after which it writes in any case.
constexpr float kIntervalSeconds = 120.0f;
constexpr int kTicksUntilAWriteInAnyCase = 5;

std::string TextOf(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

class SceneBackupUpToDateTests : public ::testing::Test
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
        if (!SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Initialize();
        if (!MarkupECS::MarkupService::IsInitialized())
            MarkupECS::MarkupService::Initialize();
    }

    // One unsaved scene of one placed object, and a backup that holds the scene.
    void SetUp() override
    {
        m_Dir = TestUtils::MakeUniqueTempDirectory("SceneBackupUpToDate");
        m_Controller.AttachToRoot(m_Root, m_World, m_Notifications, &m_History);
        m_Controller.SetAutoSaveEnabled(true);
        m_Controller.SetAutoSaveIntervalSeconds(kIntervalSeconds);
        m_Doc = m_Controller.GetDocument();
        ASSERT_NE(m_Doc, nullptr);
        m_Object = AddNamedObject("First");
        m_Scene = m_Dir / "Level.scene";
        ASSERT_TRUE(m_Doc->SaveAs(m_Scene));
        m_Doc->SetHierarchyUiCaptureForSave(
            [this]
            {
                ++m_WriteCount;
                return Scene::SceneHierarchyUi{};
            });
        m_Doc->MarkDirty();
        Tick();
        ASSERT_EQ(m_WriteCount, 1);
        m_Backup = Editor::SceneBackupPathFor(m_Scene);
        ASSERT_EQ(Editor::ReadSceneBackupFile(m_Scene), Editor::SceneBackupFile::Backup);
    }

    void TearDown() override
    {
        LeaveNothingOf(m_Scene);
        std::error_code ec;
        std::filesystem::remove_all(m_Dir, ec);
    }

    // The backup folders are in the project that all tests share: a later test would offer the backups there.
    static void LeaveNothingOf(const std::filesystem::path& scene)
    {
        std::error_code ec;
        for (const Editor::SceneRecoveryScan& kept : Editor::ScanKeptSceneBackups(scene))
            std::filesystem::remove_all(kept.Folder, ec);
        std::filesystem::remove_all(Editor::SceneBackupFolderFor(scene), ec);
        EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(scene);
    }

    void ExpectTheNextTickWritesNothing()
    {
        const int writes = m_WriteCount;
        Tick();
        EXPECT_EQ(m_WriteCount, writes);
    }

    // The next tick writes a backup that the next open offers, and the one after it has nothing to write.
    void ExpectTheNextTickWrites()
    {
        const int writes = m_WriteCount;
        Tick();
        EXPECT_EQ(m_WriteCount, writes + 1);
        EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Scene).BackupSceneUsable);
        ExpectTheNextTickWritesNothing();
    }

    ECS::EntityHandle AddNamedObject(const char* name)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, Components::Transform{});
        m_World.AddComponentImmediate(entity, Components::MakeName(name));
        return entity;
    }

    // The autosave timer compares this mark of the world with the one of its last backup.
    template <class Component>
    void ExpectAWriteIsAChange()
    {
        const Scene::SavedContentMark before = Scene::ReadSavedContentMark(m_World);
        ASSERT_NE(m_World.GetComponentForWrite<Component>(m_Object), nullptr);
        EXPECT_NE(Scene::ReadSavedContentMark(m_World), before) << ECS::ComponentTypeName<Component>();
    }

    // One interval of the autosave timer.
    void Tick() { m_Controller.TickAutoSave(kIntervalSeconds, /*inhibitWhileNotEditing*/ false); }

    World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    Editor::UndoRedoService m_History;
    UIElement m_Root{"TestRoot"};
    Editor::SceneEditorController m_Controller;
    Editor::SceneDocumentManager* m_Doc = nullptr;
    ECS::EntityHandle m_Object;
    std::filesystem::path m_Dir;
    std::filesystem::path m_Scene;
    std::filesystem::path m_Backup;
    int m_WriteCount = 0; // the writes of a scene file: each one asks for the open rows once
};

TEST_F(SceneBackupUpToDateTests, ATickWithNoChangeWritesNothing)
{
    const std::string before = TextOf(m_Backup);
    const auto writtenAt = std::filesystem::last_write_time(m_Backup);

    Tick();
    Tick();

    EXPECT_EQ(m_WriteCount, 1);
    EXPECT_EQ(std::filesystem::last_write_time(m_Backup), writtenAt);
    EXPECT_EQ(TextOf(m_Backup), before);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Scene);
    EXPECT_TRUE(scan.RecoveryPending()) << "a crash now offers the backup";
    EXPECT_FALSE(scan.OlderThanLastChanges);
}

TEST_F(SceneBackupUpToDateTests, AChangeThatTheDocumentReportsIsWritten)
{
    m_Doc->MarkDirty();
    Tick();
    EXPECT_EQ(m_WriteCount, 2);
}

TEST_F(SceneBackupUpToDateTests, AWriteThatTheDocumentHearsNothingOfIsWritten)
{
    m_World.GetComponentForWrite<Components::Transform>(m_Object)->Position.X = 77.0f;
    Tick();
    EXPECT_EQ(m_WriteCount, 2);
    EXPECT_NE(TextOf(m_Backup).find("77"), std::string::npos);
}

// A save and a backup give the rows new places in the file alone. An undo puts an object back with the place that it
// had, so the places of the other rows of the open scene must be the ones of that time.
TEST_F(SceneBackupUpToDateTests, TheUndoOfADeleteAfterAWritePutsTheObjectsBackInTheirRows)
{
    std::vector<ECS::EntityHandle> rows{m_Object};
    for (const char* const name : {"Second", "Third", "Fourth", "Fifth"})
        rows.push_back(AddNamedObject(name));
    Editor::WriteSiblingOrder(m_World, rows);
    ASSERT_TRUE(m_Doc->Save());
    const std::string saved = TextOf(m_Scene);

    for (const bool isBackup : {true, false})
    {
        SCOPED_TRACE(isBackup ? "a backup" : "a save");
        const std::vector<ECS::EntityHandle> deleted{rows[1], rows[2]};
        ASSERT_TRUE(Editor::DeleteHierarchySelection(m_World, &m_History, &m_Notifications, deleted, {}, {}));
        m_Doc->MarkDirty();
        const int writes = m_WriteCount;
        if (isBackup)
            Tick();
        else
            EXPECT_TRUE(m_Doc->Save());
        ASSERT_EQ(m_WriteCount, writes + 1);
        EXPECT_EQ(TextOf(isBackup ? m_Backup : m_Scene).find("Second"), std::string::npos);

        m_History.Undo();
        EXPECT_EQ(Editor::ChildrenInHierarchyOrder(m_World, {}), rows);
        ASSERT_TRUE(m_Doc->Save());
        EXPECT_EQ(TextOf(m_Scene), saved);
    }
}

// Who makes one object calls nothing for its row, so this frame gives the place. A game makes objects in Play, and a
// place would move each of them to another archetype.
TEST_F(SceneBackupUpToDateTests, AFrameGivesEachNewRowItsPlaceAndNoneInPlay)
{
    bool isPlaying = false;
    m_Controller.SetPlayModeProbe([&isPlaying] { return isPlaying; });
    const ECS::EntityHandle made = AddNamedObject("Made");
    ASSERT_FALSE(m_World.HasComponent<Components::HierarchyOrder>(made));
    m_Controller.Update(nullptr);
    EXPECT_TRUE(m_World.HasComponent<Components::HierarchyOrder>(made));

    isPlaying = true;
    const ECS::EntityHandle ofTheGame = AddNamedObject("Of the game");
    m_Controller.Update(nullptr);
    EXPECT_FALSE(m_World.HasComponent<Components::HierarchyOrder>(ofTheGame));
    m_Controller.SetPlayModeProbe({});
}

// The header of a section comes from components that no schema writes.
TEST_F(SceneBackupUpToDateTests, AWriteToAComponentOfASectionHeaderIsAChange)
{
    m_World.AddComponentImmediate(m_Object, Components::Parent{});
    m_World.AddComponentImmediate(m_Object, Components::MakeSceneEntityTag("first"));
    m_World.AddComponentImmediate(m_Object, Components::PrefabInstance{});
    m_World.AddComponentImmediate(m_Object, Components::SceneSubsceneInstance{});
    m_World.AddComponentImmediate(m_Object, Components::SceneLostParent{});
    m_World.AddComponentImmediate(m_Object, Components::SceneLostPrefab{});
    ExpectAWriteIsAChange<Components::Parent>();
    ExpectAWriteIsAChange<Components::SceneEntityTag>();
    ExpectAWriteIsAChange<Components::PrefabInstance>();
    ExpectAWriteIsAChange<Components::SceneSubsceneInstance>();
    ExpectAWriteIsAChange<Components::SceneLostParent>();
    ExpectAWriteIsAChange<Components::SceneLostPrefab>();
}

// A schema can take its lines from a component that is not its own (ISceneComponentSchema::GetOtherSourceTypes).
TEST_F(SceneBackupUpToDateTests, AWriteToAnotherSourceOfASchemaIsAChange)
{
    int count = 0;
    for (const Scene::ISceneComponentSchema* schema : Scene::SceneSchemaRegistry::GetAllSorted())
    {
        for (const ECS::ComponentTypeId type : schema->GetOtherSourceTypes())
        {
            const std::vector<std::uint8_t> bytes(ECS::ComponentRegistry::GetComponentInfo(type)->Size);
            ASSERT_TRUE(m_World.SetComponentBytesImmediate(m_Object, type, bytes.data(), bytes.size()));
            const Scene::SavedContentMark before = Scene::ReadSavedContentMark(m_World);
            ASSERT_TRUE(m_World.SetComponentBytesImmediate(m_Object, type, bytes.data(), bytes.size()));
            EXPECT_NE(Scene::ReadSavedContentMark(m_World), before) << schema->GetComponentName();
            ++count;
        }
    }
    EXPECT_GT(count, 0) << "the loaded state path of an agent is such a source";
}

TEST_F(SceneBackupUpToDateTests, AnObjectThatComesOrGoesIsWritten)
{
    const ECS::EntityHandle second = AddNamedObject("Second");
    Tick();
    EXPECT_EQ(m_WriteCount, 2);
    EXPECT_NE(TextOf(m_Backup).find("Second"), std::string::npos);

    // The newest write is now in another object, so the object that goes takes no version with it.
    m_World.GetComponentForWrite<Components::Transform>(m_Object)->Position.X = 3.0f;
    Tick();
    EXPECT_EQ(m_WriteCount, 3);
    m_World.DestroyEntity(second);
    m_World.ProcessCommands();
    Tick();
    EXPECT_EQ(m_WriteCount, 4);
    EXPECT_EQ(TextOf(m_Backup).find("Second"), std::string::npos);
}

// The control points of a spline are outside the world, and an edit of one stamps no component.
TEST_F(SceneBackupUpToDateTests, AnEditedSplinePointIsWritten)
{
    SplineECS::SplineService& splines = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle handle = splines.CreateSpline();
    Spline::SplineControlPoint point{};
    splines.GetSplineData(handle)->Points = {point, point};
    splines.RebuildCache(handle);
    Components::SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    m_World.AddComponentImmediate(m_Object, spline);
    Tick();
    ASSERT_EQ(m_WriteCount, 2);

    splines.GetSplineData(handle)->Points[0].Position.x = 88.0f;
    splines.RebuildCache(handle);
    Tick();
    EXPECT_EQ(m_WriteCount, 3);
    EXPECT_NE(TextOf(m_Backup).find("88"), std::string::npos);
    splines.DestroySpline(handle);
}

// The notes of a mark-up are outside the world too. Each edit of them stamps the Markup component.
TEST_F(SceneBackupUpToDateTests, ACommentOnAMarkupIsWritten)
{
    m_World.AddComponentImmediate(m_Object, Components::Markup{});
    Tick();
    ASSERT_EQ(m_WriteCount, 2);

    ASSERT_TRUE(MarkupECS::MarkupService::Get().AddComment(m_World, m_Object, Components::MarkupAuthor::User, 1,
                                                           "Lower this wall"));
    Tick();
    EXPECT_EQ(m_WriteCount, 3);
    EXPECT_NE(TextOf(m_Backup).find("Lower this wall"), std::string::npos);
}

// What the engine makes while it runs is in no file.
TEST_F(SceneBackupUpToDateTests, AnObjectThatNoFileHoldsIsNoChange)
{
    const ECS::EntityHandle made = AddNamedObject("Made");
    m_World.AddComponentImmediate(made, Components::RuntimeOnlyEntity{});
    Tick();
    const int writes = m_WriteCount;

    m_World.GetComponentForWrite<Components::Transform>(made)->Position.X = 5.0f;
    Tick();
    EXPECT_EQ(m_WriteCount, writes);
}

TEST_F(SceneBackupUpToDateTests, AnOpenEditIsWrittenAtEachTick)
{
    const auto capture = [](const int&, Editor::HistorySnapshotTarget::Snapshot& out)
    {
        out = {1};
        return true;
    };
    const auto apply = [](const int&, const Editor::HistorySnapshotTarget::Snapshot&) { return true; };
    auto edit = m_History.BeginInteractiveEdit("Drag", Editor::HistorySnapshotTarget(0, capture, apply));
    Tick();
    Tick();
    EXPECT_EQ(m_WriteCount, 3);
    edit.Cancel();
}

TEST_F(SceneBackupUpToDateTests, ABackupThatIsGoneIsWrittenAgain)
{
    ASSERT_TRUE(std::filesystem::remove(m_Backup));
    Tick();
    EXPECT_EQ(m_WriteCount, 2);
    EXPECT_EQ(Editor::ReadSceneBackupFile(m_Scene), Editor::SceneBackupFile::Backup);
}

// A save keeps the comments that a pull or another program changed in the scene file, so the next backup has them too.
TEST_F(SceneBackupUpToDateTests, TheNextBackupHasTheCommentsThatAnotherProgramWroteIntoTheSceneFile)
{
    const auto savedTime = std::filesystem::last_write_time(m_Scene);
    const std::string saved = TextOf(m_Scene);
    std::ofstream(m_Scene, std::ios::binary) << "; the walls are dry\n" << saved;
    std::filesystem::last_write_time(m_Scene, savedTime + std::chrono::seconds(1));

    Tick();
    EXPECT_EQ(m_WriteCount, 2);
    EXPECT_NE(TextOf(m_Backup).find("; the walls are dry\n"), std::string::npos) << TextOf(m_Backup);
    Tick();
    EXPECT_EQ(m_WriteCount, 2);
    EXPECT_TRUE(Editor::RestoresAsNewScene(Editor::ScanForSceneRecovery(m_Scene))) << "a Restore replaces that file";
}

// A clock that was changed, or another program, can give the scene file a time after each backup. The next open offers
// the backup all the same, so it holds the scene and stays.
TEST_F(SceneBackupUpToDateTests, ABackupThatIsOlderThanTheSceneFileIsWrittenOnceAndOffered)
{
    std::filesystem::last_write_time(m_Scene, std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));
    Tick();
    EXPECT_EQ(m_WriteCount, 2);
    Tick();
    EXPECT_EQ(m_WriteCount, 2);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Scene);
    EXPECT_TRUE(scan.NewerSceneTime.has_value()) << "this case tests nothing";
    EXPECT_TRUE(scan.BackupSceneUsable);
    EXPECT_FALSE(Editor::RestoresAsNewScene(scan)) << "nobody changed the text of the scene file";
}

// Two editors have opened the scene and share its backup folder.
TEST_F(SceneBackupUpToDateTests, ABackupThatAnotherEditorWroteIsWrittenAgain)
{
    ASSERT_TRUE(m_Doc->OpenSceneReplace(m_Scene));
    AddNamedObject("Of this editor");
    m_Doc->MarkDirty();
    Tick();
    ASSERT_EQ(m_WriteCount, 2);
    const std::string ownBackup = TextOf(m_Backup);
    World otherWorld;
    Editor::SceneDocumentManager other;
    other.SetWorld(&otherWorld);
    ASSERT_TRUE(other.OpenSceneReplace(m_Scene));
    otherWorld.AddComponentImmediate(otherWorld.CreateEntity(), Components::MakeName("Of the other editor"));
    other.MarkDirty();
    ASSERT_EQ(other.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_NE(TextOf(m_Backup), ownBackup);

    Tick();
    EXPECT_EQ(m_WriteCount, 3);
    EXPECT_EQ(TextOf(m_Backup), ownBackup);
    Tick();
    EXPECT_EQ(m_WriteCount, 3);
}

// Two editors write at the same time: the manifest names this document, and the file is the one that the other editor
// finished later.
TEST_F(SceneBackupUpToDateTests, ABackupFileThatAnotherEditorFinishedLaterIsWrittenAgain)
{
    const std::string ownBackup = TextOf(m_Backup);
    const auto writtenAt = std::filesystem::last_write_time(m_Backup);
    std::ofstream(m_Backup, std::ios::binary | std::ios::app) << "\n# Of the other editor\n";
    std::filesystem::last_write_time(m_Backup, writtenAt + std::chrono::milliseconds(1));
    ASSERT_EQ(Editor::ReadSceneBackupFile(m_Scene), Editor::SceneBackupFile::Backup);

    Tick();
    EXPECT_EQ(m_WriteCount, 2);
    EXPECT_EQ(TextOf(m_Backup), ownBackup);
    Tick();
    EXPECT_EQ(m_WriteCount, 2);
}

// The other editor named itself in the manifest and did not write its backup yet.
TEST_F(SceneBackupUpToDateTests, ABackupWhoseManifestNamesAnotherEditorIsWrittenAgain)
{
    ASSERT_TRUE(m_Doc->OpenSceneReplace(m_Scene));
    m_Doc->MarkDirty();
    Tick();
    ASSERT_EQ(m_WriteCount, 2);
    ASSERT_TRUE(Editor::RecordSceneInBackupManifest(m_Scene, "another document", {}, false, {}));

    Tick();
    EXPECT_EQ(m_WriteCount, 3);
    Tick();
    EXPECT_EQ(m_WriteCount, 3);
}

// Another editor saved the scene and wrote a backup, and the manifest then does not take the scene file that the
// changes of this document began from. A Restore would write over the scene that the other editor saved.
TEST_F(SceneBackupUpToDateTests, ASceneFileThatTheManifestDidNotTakeIsWrittenAtTheNextTick)
{
    ASSERT_TRUE(m_Doc->OpenSceneReplace(m_Scene));
    const AssetFileContent opened = AssetFileContentOf(TextOf(m_Scene));
    World otherWorld;
    Editor::SceneDocumentManager other;
    other.SetWorld(&otherWorld);
    ASSERT_TRUE(other.OpenSceneReplace(m_Scene));
    otherWorld.AddComponentImmediate(otherWorld.CreateEntity(), Components::MakeName("Of the other editor"));
    other.MarkDirty();
    ASSERT_TRUE(other.Save());
    other.MarkDirty();
    ASSERT_EQ(other.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    m_Doc->MarkDirty();
    const std::filesystem::path manifest = Editor::SceneBackupFolderFor(m_Scene) / "Manifest.json";
    std::optional<ScopedReadOnlyFile> readOnly;
    // The capture runs after the first write of the manifest in a tick and before the last one.
    m_Doc->SetEditorCameraCapture(
        [&]
        {
            readOnly.emplace(manifest);
            return Scene::SceneEditorCamera{};
        });
    Tick();
    readOnly.reset();
    m_Doc->SetEditorCameraCapture(nullptr);
    ASSERT_FALSE(Editor::RestoresAsNewScene(Editor::ScanForSceneRecovery(m_Scene))) << "this case tests nothing";

    ExpectTheNextTickWrites();
    EXPECT_EQ(Editor::ScanForSceneRecovery(m_Scene).SceneFile, std::optional(opened));
    EXPECT_TRUE(Editor::RestoresAsNewScene(Editor::ScanForSceneRecovery(m_Scene)));
}

// The start of the editor keeps the backup of the last session until the user answers. It has no change of this
// session.
TEST_F(SceneBackupUpToDateTests, AKeptBackupIsNoBackupOfThisSession)
{
    ExpectTheNextTickWritesNothing();
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Scene)));
    ASSERT_TRUE(m_Doc->OpenSceneReplace(m_Scene));
    m_Doc->MarkDirty();

    ExpectTheNextTickWrites();
    EXPECT_EQ(Editor::ScanKeptSceneBackups(m_Scene).size(), 1u);
}

// A program holds the backup while the scene is saved, so the save leaves it and marks it. No open offers it then.
TEST_F(SceneBackupUpToDateTests, AChangeAfterASaveThatLeftTheBackupIsWritten)
{
    ExpectTheNextTickWritesNothing();
    {
        const std::ifstream held(m_Backup, std::ios::binary); // Windows deletes no open file
        const std::filesystem::path folder = m_Backup.parent_path();
        const auto write = std::filesystem::perms::owner_write;
        std::filesystem::permissions(folder, write, std::filesystem::perm_options::remove); // the other platforms
        EXPECT_TRUE(m_Doc->Save());
        std::filesystem::permissions(folder, write, std::filesystem::perm_options::add);
    }
    ASSERT_TRUE(std::filesystem::exists(m_Backup)) << "this case tests nothing";
    ASSERT_FALSE(Editor::ScanForSceneRecovery(m_Scene).BackupSceneUsable) << "this case tests nothing";

    m_Doc->MarkDirty();
    ExpectTheNextTickWrites();
}

// The restored backup stays on the disk, and the first change after the Restore is one that the document does not hear.
TEST_F(SceneBackupUpToDateTests, AChangeAfterARestoreIsWritten)
{
    ExpectTheNextTickWritesNothing();
    ASSERT_TRUE(m_Doc->OpenSceneRecovered(m_Backup, m_Scene));
    AddNamedObject("After the Restore");

    ExpectTheNextTickWrites();
    EXPECT_NE(TextOf(m_Backup).find("After the Restore"), std::string::npos);
}

TEST_F(SceneBackupUpToDateTests, AChangeAfterASaveAsIsWritten)
{
    ExpectTheNextTickWritesNothing();
    const std::filesystem::path before = std::exchange(m_Scene, m_Dir / "Next.scene");
    ASSERT_TRUE(m_Doc->SaveAs(m_Scene));
    LeaveNothingOf(before);

    m_Doc->MarkDirty();
    ExpectTheNextTickWrites();
}

TEST_F(SceneBackupUpToDateTests, AnotherWorldHasAnotherMark)
{
    World first;
    World second;
    EXPECT_EQ(Scene::ReadSavedContentMark(first), Scene::ReadSavedContentMark(first));
    EXPECT_NE(Scene::ReadSavedContentMark(first), Scene::ReadSavedContentMark(second));
}

// A write that failed marks the backup on disk as older than the last changes, also when nothing changed. The next tick
// writes one that is not.
TEST_F(SceneBackupUpToDateTests, AfterAFailedWriteTheNextTickWrites)
{
    m_Doc->SetEditorCameraCapture([]() -> Scene::SceneEditorCamera { throw std::runtime_error("broken"); });
    EXPECT_EQ(m_Doc->SaveBackupCopy(), Editor::SceneBackupWrite::Failed);
    m_Doc->SetEditorCameraCapture(nullptr);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Scene).OlderThanLastChanges);
    const int writes = m_WriteCount;
    Tick();
    EXPECT_EQ(m_WriteCount, writes + 1);
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Scene).OlderThanLastChanges);
}

// The backup is good again, but its manifest still says that it is older, because the mark could not be taken away. The
// next tick tries again, also when nothing changed.
TEST_F(SceneBackupUpToDateTests, AMarkThatWasNotTakenAwayIsTriedAgain)
{
    m_Doc->SetEditorCameraCapture([]() -> Scene::SceneEditorCamera { throw std::runtime_error("broken"); });
    ASSERT_EQ(m_Doc->SaveBackupCopy(), Editor::SceneBackupWrite::Failed);
    const std::filesystem::path manifest = Editor::SceneBackupFolderFor(m_Scene) / "Manifest.json";
    std::optional<ScopedReadOnlyFile> readOnly;
    // The capture runs after the first write of the manifest in a tick and before the last one.
    m_Doc->SetEditorCameraCapture(
        [&]
        {
            readOnly.emplace(manifest);
            return Scene::SceneEditorCamera{};
        });
    Tick();
    readOnly.reset();
    m_Doc->SetEditorCameraCapture(nullptr);
    ASSERT_TRUE(Editor::ScanForSceneRecovery(m_Scene).OlderThanLastChanges) << "this case tests nothing";

    Tick();
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Scene).OlderThanLastChanges);
}

// A write through a pointer that was taken before the backup leaves no trace. The limit bounds what a crash loses.
TEST_F(SceneBackupUpToDateTests, AWriteThatLeavesNoTraceIsInTheBackupAfterTenMinutes)
{
    Components::Transform* kept = m_World.GetComponentForWrite<Components::Transform>(m_Object);
    Tick();
    ASSERT_EQ(m_WriteCount, 2);
    kept->Position.X = 99.0f;

    for (int tick = 1; tick < kTicksUntilAWriteInAnyCase; ++tick)
        Tick();
    EXPECT_EQ(m_WriteCount, 2);
    Tick();
    EXPECT_EQ(m_WriteCount, 3);
    EXPECT_NE(TextOf(m_Backup).find("99"), std::string::npos);
}

// A caller that asks for a write gets one: a project switch counts on it.
TEST_F(SceneBackupUpToDateTests, ARequestToWriteWritesAnUnchangedScene)
{
    EXPECT_EQ(m_Doc->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_EQ(m_WriteCount, 2);
    EXPECT_EQ(m_Doc->SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged), Editor::SceneBackupWrite::UpToDate);
}
} // namespace
