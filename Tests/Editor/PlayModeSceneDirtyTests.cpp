// Play and Stop are no edit of the scene: a clean scene stays clean, a dirty scene stays dirty,
// and the undo of the last edit before Play returns the scene to its saved state.

#include <gtest/gtest.h>

#include "ComponentRelayoutFixture.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ScenePointerTestRay.h"

#include "Components/Name.h"
#include "Components/Rendering/Light.h"
#include "Components/SceneEntityTag.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "UI/UIElement.h"

#include "EditorChangeNotifications.h"
#include "PlayMode/PlayModeManager.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "Scene/SceneIO.h"
#include "SceneView/SceneViewGizmos.h"
#include "SceneView/TransformTool.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedEditorUserDataRoot.h"
#include "TestTempDir.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/UndoRedoService.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// A saved scene with one entity, its scene editor, its history and the play-mode manager on its world.
// Play takes its snapshot through the scene editor, as in the editor.
class PlayModeSceneDirtyTest : public ::testing::Test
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
        m_Entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Entity, Components::Name{"Crate"});
        m_SceneEditor.AttachToRoot(m_Root, m_World, m_Notifications, &m_History);
        m_SceneEditor.SetPlayModeProbe([this]() { return m_PlayMode.GetState() != PlayModeState::Edit; });
        m_Document = m_SceneEditor.GetDocument();
        ASSERT_NE(m_Document, nullptr);
        m_Document->MarkClean();
        m_PlayMode.SetWorld(&m_World);
        m_PlayMode.SetUndoRedo(&m_History);
        m_PlayMode.SetChangeNotifications(&m_Notifications);
        m_PlayMode.SetSceneEditor(&m_SceneEditor);
    }

    void DeleteEntity()
    {
        m_History.Execute(std::make_unique<DeleteEntitiesCommand>("Delete Entity", &m_World, &m_Notifications,
                                                                  std::vector<ECS::EntityHandle>{m_Entity}));
    }

    ECS::World m_World;
    ECS::EntityHandle m_Entity;
    EditorChangeNotifications m_Notifications;
    UndoRedoService m_History;
    UIElement m_Root{"PlayModeSceneDirtyRoot"};
    SceneEditorController m_SceneEditor;
    SceneDocumentManager* m_Document = nullptr;
    PlayModeManager m_PlayMode;
};

TEST_F(PlayModeSceneDirtyTest, PlayAndStopLeaveACleanSceneClean)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    EXPECT_FALSE(m_Document->IsDirty()) << "Play marked the clean scene dirty";

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(m_Document->IsDirty()) << "Stop marked the clean scene dirty";
}

// A new scene in Play would clear the world, and Stop would then put the old scene back into an untitled document.
TEST_F(PlayModeSceneDirtyTest, NewSceneIsRefusedInPlay)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    TestStubs::LastSceneViewNotice().clear();
    m_SceneEditor.RequestNewScene();
    m_SceneEditor.Update(nullptr);
    EXPECT_EQ(TestStubs::LastSceneViewNotice(),
              "A new scene did not open: Play Mode is running. Stop Play Mode, then make the new scene.");
    EXPECT_TRUE(m_World.IsValid(m_Entity)) << "the new scene replaced the world of Play";
    m_PlayMode.ExitPlayMode();

    m_SceneEditor.RequestNewScene();
    m_SceneEditor.Update(nullptr);
    EXPECT_FALSE(m_World.IsValid(m_Entity)) << "in Edit mode a new scene replaces the world";
}

// The mouse button is still down when Play stops, for example because a script asks for it. The rest of the drag would
// take the entity of the scene to its place in Play, with no undo step, and the scene would still show as saved.
TEST_F(PlayModeSceneDirtyTest, AGizmoDragOfPlayLeavesTheSceneAtStop)
{
    Components::Transform start{};
    start.SetIdentity();
    m_World.AddComponentImmediate(m_Entity, start);
    m_Document->MarkClean();
    SceneTools::TransformTool tool(m_World);
    tool.SetUndoRedoService(&m_History);
    tool.SetChangeNotifications(&m_Notifications);
    tool.SetMode(SceneTools::TransformMode::Translate);
    m_PlayMode.EnterPlayMode();
    tool.SetTargetEntity(m_Entity);
    tool.SetPivot(Mathematics::WorldPosition{});
    SceneTools::GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_EQ(collector.GetGizmos().size(), 1u);
    const auto drag = [&collector](SceneTools::PointerPhase phase, float x)
    {
        SceneTools::ScenePointerEvent event{};
        event.button = SceneTools::PointerButton::Left;
        event.phase = phase;
        TestStubs::SetTestPointerRay(event, {x, 0.0f, 5.0f}, {0.0f, 0.0f, -1.0f});
        SceneTools::GizmoHit axisX{};
        axisX.kind = SceneTools::GizmoHitKind::Axis;
        collector.GetGizmos()[0]->HandlePointerEvent(event, axisX);
    };
    const auto placeX = [this] { return m_World.GetComponent<Components::Transform>(m_Entity)->Position.X; };

    drag(SceneTools::PointerPhase::Down, 0.0f);
    drag(SceneTools::PointerPhase::Move, 1.0f);
    ASSERT_DOUBLE_EQ(placeX(), 1.0);
    m_PlayMode.ExitPlayMode();
    ASSERT_TRUE(m_World.IsValid(m_Entity)) << "Stop gave the entity another handle";
    ASSERT_DOUBLE_EQ(placeX(), 0.0);
    drag(SceneTools::PointerPhase::Move, 2.0f);
    EXPECT_DOUBLE_EQ(placeX(), 0.0) << "the drag went on after Stop";
    drag(SceneTools::PointerPhase::Up, 2.0f);
    EXPECT_DOUBLE_EQ(placeX(), 0.0);
    EXPECT_FALSE(m_Document->IsDirty());
}

TEST_F(PlayModeSceneDirtyTest, ThePlayEntryChangeLeavesACleanSceneClean)
{
    // Play entry sends this change; here it is sent alone, without a Play session.
    NotifyWorldStructure(&m_Notifications, &m_World, EditorChangeNotifications::StructureChange::PlayBegan);
    EXPECT_FALSE(m_Document->IsDirty()) << "the Play entry change marked the clean scene dirty";
}

TEST_F(PlayModeSceneDirtyTest, PlayAndStopKeepAnEditDirtyAndItsUndoCleansTheScene)
{
    DeleteEntity();
    ASSERT_TRUE(m_Document->IsDirty());

    m_PlayMode.EnterPlayMode();
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_TRUE(m_Document->IsDirty()) << "Stop lost the edit made before Play";

    m_History.Undo();
    EXPECT_TRUE(m_World.IsValid(m_Entity));
    EXPECT_FALSE(m_Document->IsDirty()) << "the undo of the only edit left the scene marked unsaved";
}

TEST_F(PlayModeSceneDirtyTest, AnEntityThatLostItsLastComponentIsDeletedAfterPlayAndStop)
{
    m_World.RemoveComponentImmediate<Components::Name>(m_Entity);
    m_PlayMode.EnterPlayMode();
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    ASSERT_TRUE(m_World.IsValid(m_Entity));

    DeleteEntity();
    EXPECT_FALSE(m_World.IsValid(m_Entity)) << "the delete left the entity and is a step that changes nothing";

    m_History.Undo();
    EXPECT_TRUE(m_World.IsValid(m_Entity)) << "undo did not bring the entity back";
}

// The game loads its next level during Play, which clears the world.
TEST_F(PlayModeSceneDirtyTest, AnEditBeforePlayIsUndoneAfterTheGameLoadedAnotherScene)
{
    auto edit = m_History.BeginInteractiveEdit(
        "Rename", MultiEntityUndo::MakeComponentSnapshotTarget(
                      &m_World, {m_Entity}, ECS::GetComponentTypeId<Components::Name>(), &m_Notifications));
    m_World.AddComponentImmediate(m_Entity, Components::Name{"Barrel"});
    edit.Commit();
    ASSERT_EQ(m_History.GetUndoCount(), 1u);

    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    m_World.Clear();
    const ECS::EntityHandle ofTheNextLevel = m_World.CreateHandle(Components::Name{"Door"});
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    ASSERT_TRUE(m_World.IsValid(m_Entity));
    EXPECT_EQ(m_World.GetComponent<Components::Name>(m_Entity)->View(), "Barrel");
    EXPECT_FALSE(m_World.IsValid(ofTheNextLevel)) << "a handle of the next level names an entity of the open scene";

    m_History.Undo();
    EXPECT_EQ(m_World.GetComponent<Components::Name>(m_Entity)->View(), "Crate");
    m_History.Redo();
    EXPECT_EQ(m_World.GetComponent<Components::Name>(m_Entity)->View(), "Barrel");
}

TEST_F(PlayModeSceneDirtyTest, AStructureChangeOutsideTheHistoryDuringPlayIsGoneAfterStop)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    const ECS::EntityHandle madeInPlay = m_World.CreateEntity();
    NotifyWorldStructure(&m_Notifications, &m_World);
    EXPECT_TRUE(m_Document->IsDirty()) << "a change in Play that no history holds did not mark the scene";

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(m_World.IsValid(madeInPlay));
    EXPECT_FALSE(m_Document->IsDirty()) << "Stop restored the world but kept the mark of the change in Play";
}

// A script reload during Play keeps the values of the running game as scene lines. A save writes the lines.
TEST_F(PlayModeSceneDirtyTest, ALineKeptDuringPlayIsGoneAfterStop)
{
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    ECS::PreservedField line{"Name", "Health", "3", ECS::GetComponentTypeId<Components::Name>()};
    line.AwaitsField = true;
    m_World.GetUnresolvedComponents().AddField(m_Entity, std::move(line));

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_TRUE(m_World.IsValid(m_Entity));
    const ECS::UnresolvedComponentStore* store = m_World.TryGetUnresolvedComponents();
    EXPECT_TRUE(!store || store->FieldsEmpty()) << "Stop kept a value of the running game for the next save";
}

// The load cannot read one value of a script component and one of the light, and no module has the third component.
// The script value is edited, the entity is deleted, and the scene plays and stops. The two undo steps give the saved
// file back byte for byte.
TEST_F(PlayModeSceneDirtyTest, TheUndoOfAnEditAndADeleteFromBeforePlayGivesTheSavedFileBack)
{
    const ECS::Test::RelayoutComponent stats("UndoneRowStats", {{"Health"}, {"Armor"}});
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "PlayModeSceneDirtyUndoneRow.scene";
    std::ofstream(path, std::ios::binary) << "[scene name=\"Row\" version=1]\n\n"
                                             "[entity id=\"lamp\"]\n"
                                             "Light.type = NotANumber\nLight.intensity = 7\n"
                                             "UndoneRowStats.Health = 30\nUndoneRowStats.Armor = Heavy\n"
                                             "NoModuleHasThis.Height = 2\n\n"
                                             "[entity id=\"other\"]\nLight.intensity = 3\n";
    const auto loaded = Scene::ReadSceneInto(m_World, path);
    ASSERT_TRUE(loaded) << loaded.Error->message;
    const auto savedText = [&]
    {
        const auto written = Scene::WriteSceneFile(m_World, path);
        EXPECT_TRUE(written) << written.Error->message;
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    const std::string before = savedText();
    for (const char* line : {"Light.type = NotANumber", "UndoneRowStats.Armor = Heavy", "NoModuleHasThis.Height = 2"})
        ASSERT_NE(before.find(line), std::string::npos) << line << "\n" << before;
    m_World.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&](ECS::EntityHandle entity, const Components::SceneEntityTag&)
        {
            if (m_World.HasComponent(entity, stats.Id()))
                m_Entity = entity;
        });
    ASSERT_TRUE(m_World.IsValid(m_Entity));

    auto edit = m_History.BeginInteractiveEdit(
        "Set Armor",
        MultiEntityUndo::MakeComponentSnapshotTarget(&m_World, {m_Entity}, stats.Id(), &m_Notifications));
    ASSERT_TRUE(stats.Set(m_World, m_Entity, {30.0f, 5.0f}));
    edit.Commit();
    EXPECT_EQ(savedText().find("Heavy"), std::string::npos) << "the value replaces the text";
    DeleteEntity();
    ASSERT_EQ(m_History.GetUndoCount(), 2u);

    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);

    m_History.Undo();
    EXPECT_EQ(stats.Get(m_World, m_Entity), (std::vector<float>{30.0f, 5.0f}));
    EXPECT_EQ(savedText().find("Heavy"), std::string::npos) << "the undo of the delete brings the edited value back";
    m_History.Undo();
    EXPECT_EQ(savedText(), before);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST_F(PlayModeSceneDirtyTest, AChangeOutsideTheHistoryBeforePlayStaysMarkedAfterStop)
{
    m_World.CreateEntity();
    NotifyWorldStructure(&m_Notifications, &m_World);
    ASSERT_TRUE(m_Document->IsDirty());

    m_PlayMode.EnterPlayMode();
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_TRUE(m_Document->IsDirty()) << "Stop cleared the mark of a change made before Play";
}

TEST_F(PlayModeSceneDirtyTest, AnEditKeptAtTheChangeReviewMarksTheSceneAndItsUndoCleansIt)
{
    m_PlayMode.EnterPlayMode();
    DeleteEntity();
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::ChangeReview);
    EXPECT_TRUE(m_World.IsValid(m_Entity));

    m_PlayMode.ApplyPendingChanges({});
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(m_World.IsValid(m_Entity));
    EXPECT_TRUE(m_Document->IsDirty()) << "the edit kept at the change review did not mark the scene";

    m_History.Undo();
    EXPECT_TRUE(m_World.IsValid(m_Entity));
    EXPECT_FALSE(m_Document->IsDirty()) << "the undo of the kept edit left the scene marked unsaved";
}

TEST_F(PlayModeSceneDirtyTest, AnEditDroppedAtTheChangeReviewLeavesTheSceneClean)
{
    m_PlayMode.EnterPlayMode();
    DeleteEntity();
    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::ChangeReview);

    m_PlayMode.ApplyPendingChanges({false});
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_TRUE(m_World.IsValid(m_Entity));
    EXPECT_FALSE(m_Document->IsDirty()) << "the edit dropped at the change review marked the scene";
}

// Nobody can answer the change review after a lost graphics device. The file gets the scene as it was before Play, with
// no position of the game, and the text names the edit that is not in it.
TEST_F(PlayModeSceneDirtyTest, ASaveWithoutAScreenDuringPlayWritesTheSceneFromBeforePlay)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_play_save")};
    const ScopedEditorUserDataRoot userData{folder.Path() / "UserData"}; // the recent scenes
    const std::filesystem::path scene = folder.Path() / "Yard.scene";
    const auto moveTo = [this](double x)
    {
        Components::Transform transform;
        transform.Position = {x, 0.0, 0.0};
        m_World.AddComponentImmediate(m_Entity, transform);
    };
    const auto savedText = [&scene]
    {
        std::ifstream file(scene, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    moveTo(1.0);
    ASSERT_TRUE(m_Document->SaveAs(scene));
    const std::string before = savedText();
    moveTo(2.0);
    ASSERT_TRUE(m_Document->Save());
    const std::string authored = savedText();
    ASSERT_NE(authored, before);
    moveTo(1.0);
    ASSERT_TRUE(m_Document->Save());
    moveTo(2.0);
    NotifyWorldStructure(&m_Notifications, &m_World);
    ASSERT_TRUE(m_Document->IsDirty());

    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    moveTo(50.0);
    DeleteEntity();
    const std::vector<std::string> dropped = m_PlayMode.ExitPlayModeWithoutReview();
    EXPECT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(dropped, std::vector<std::string>{"Delete Entity"});

    const std::string text = m_SceneEditor.SaveAllWithoutAScreen(dropped);
    EXPECT_EQ(text, "Not in the scene: 1 edit(s) made while Play ran (Delete Entity).");
    EXPECT_EQ(savedText(), authored);
    EXPECT_FALSE(m_Document->IsDirty());
}

} // namespace
} // namespace GameEngine::Editor
