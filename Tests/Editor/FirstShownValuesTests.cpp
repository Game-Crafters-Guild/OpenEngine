// "Reset ... values" gives an entity the values that it had when the Inspector first showed it. Each open of a scene gives
// the entity handles again from the start, so the values of an entity must not go to another one with the same handle.

#include "Inspectors/SavedComponentSettings/FirstShownValues.h"

#include "../TestTempDir.h"
#include "Components/Rendering/Light.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/SavedComponentSettings/ComponentSettings.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "Scene/SceneWorldSnapshot.h"
#include "ScopedEditorUserDataRoot.h"
#include "UI/UIElement.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr ECS::ComponentTypeId kLight = ECS::GetComponentTypeId<Components::Light>();

class FirstShownValuesTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            return;
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        ASSERT_TRUE(engine.Initialize(config));
    }

    void SetUp() override
    {
        m_Controller.AttachToRoot(m_Root, m_World, m_Notifications, nullptr);
        Open(WriteScene("First", 3.0f));
        m_Lamp = Lamps().front();
        Show(m_Lamp);
    }

    // A scene with more lamps than a new scene has entities, so that each entity of a new scene has the handle of one.
    std::filesystem::path WriteScene(const std::string& name, float32 intensity) const
    {
        constexpr int kLamps = 16;
        const std::filesystem::path path = m_Folder.Path() / (name + ".scene");
        std::ofstream out(path, std::ios::binary);
        out << "[scene name=\"" << name << "\" version=1]\n";
        for (int lamp = 0; lamp < kLamps; ++lamp)
            out << "\n[entity id=\"lamp" << lamp << "\"]\nLight.intensity = " << intensity << "\n";
        return path;
    }

    void Open(const std::filesystem::path& scene, bool additive = false)
    {
        EXPECT_TRUE(m_Controller.RequestOpenScene(scene, additive,
                                                  Editor::SceneEditorController::OpenRestorePolicy::Discard));
        m_Controller.Update(nullptr);
    }

    std::vector<ECS::EntityHandle> Lamps()
    {
        std::vector<ECS::EntityHandle> lamps;
        m_World.Query<ECS::Read<Components::Light>>().Each([&lamps](ECS::EntityHandle entity, const Components::Light&)
                                                           { lamps.push_back(entity); });
        std::ranges::sort(lamps);
        return lamps;
    }

    // As the Inspector does when a person selects the entity.
    void Show(ECS::EntityHandle entity, bool isEditing = true)
    {
        m_Values.Remember(m_World, entity, {&kLight, 1}, isEditing);
    }

    void Edit(ECS::EntityHandle entity, float32 intensity)
    {
        m_World.GetComponentForWrite<Components::Light>(entity)->Intensity = intensity;
    }

    // The intensity after the menu row "Reset Light values".
    float32 Reset(ECS::EntityHandle entity)
    {
        std::vector<std::uint8_t> values;
        std::string error;
        EXPECT_TRUE(m_Values.Find(m_World, entity, kLight, values));
        EXPECT_TRUE(Editor::ResetComponentValues(m_World, entity, kLight, std::move(values), nullptr, &m_Undo,
                                                 &m_Notifications, error))
            << error;
        return m_World.GetComponent<Components::Light>(entity)->Intensity;
    }

    // Shows the entity that has the handle of the lamp of the first scene now, and resets it.
    float32 ShowAndResetTheSameHandle()
    {
        EXPECT_TRUE(m_World.HasComponent(m_Lamp, kLight)) << "no light has the handle of the lamp, so this proves nothing";
        if (!m_World.HasComponent(m_Lamp, kLight))
            return -1.0f;
        Show(m_Lamp);
        return Reset(m_Lamp);
    }

    TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("FirstShownValues")};
    ScopedEditorUserDataRoot m_UserData{m_Folder.Path() / "UserData"};
    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    Editor::UndoRedoService m_Undo;
    UIElement m_Root{"TestRoot"};
    Editor::SceneEditorController m_Controller;
    Editor::FirstShownValues m_Values;
    ECS::EntityHandle m_Lamp;
};
} // namespace

TEST_F(FirstShownValuesTest, AResetKeepsTheValuesOfAnotherSceneThatOpened)
{
    Open(WriteScene("Second", 10.0f));
    EXPECT_EQ(ShowAndResetTheSameHandle(), 10.0f) << "the light has the value of the scene that was open before";
}

// An open of the same file, Revert Scene and the reload after another program changed the file.
TEST_F(FirstShownValuesTest, AResetKeepsTheValuesOfAChangedFileThatOpensAgain)
{
    Open(WriteScene("First", 7.0f));
    EXPECT_EQ(ShowAndResetTheSameHandle(), 7.0f) << "the light has the value that the file had before";

    WriteScene("First", 8.0f);
    m_Controller.MarkSceneDirty();
    m_Controller.RequestRevertScene();
    std::string error;
    ASSERT_TRUE(m_Controller.RespondToActiveModal("confirm", &error)) << error;
    m_Controller.Update(nullptr);
    EXPECT_EQ(ShowAndResetTheSameHandle(), 8.0f) << "Revert Scene did not end the values of the text before";
}

TEST_F(FirstShownValuesTest, AResetKeepsTheValuesOfARestoredBackup)
{
    const std::filesystem::path backup = WriteScene("Backup", 12.0f);
    ASSERT_TRUE(m_Controller.GetDocument()->OpenSceneRecovered(backup, m_Folder.Path() / "First.scene"));
    EXPECT_EQ(ShowAndResetTheSameHandle(), 12.0f);
}

// A switch of the project leaves an untitled scene first, by the same function.
TEST_F(FirstShownValuesTest, AResetKeepsTheValuesOfANewScene)
{
    for (const ECS::EntityHandle lamp : Lamps())
        Show(lamp);
    m_Controller.GetDocument()->NewSceneUntitled(nullptr);
    m_World.ProcessCommands();
    const std::vector<ECS::EntityHandle> lamps = Lamps();
    ASSERT_FALSE(lamps.empty());
    m_Lamp = lamps.front();
    const float32 seeded = m_World.GetComponent<Components::Light>(m_Lamp)->Intensity;
    ASSERT_NE(seeded, 3.0f);
    EXPECT_EQ(ShowAndResetTheSameHandle(), seeded);
}

TEST_F(FirstShownValuesTest, ASceneAddedBesideTheOpenOneLeavesTheValues)
{
    Open(WriteScene("Second", 10.0f), true);
    ASSERT_EQ(Lamps().size(), 32u);
    Show(Lamps().back());
    Edit(m_Lamp, 9.0f);
    EXPECT_EQ(ShowAndResetTheSameHandle(), 3.0f);
    Edit(Lamps().back(), 9.0f);
    EXPECT_EQ(Reset(Lamps().back()), 10.0f);
}

TEST_F(FirstShownValuesTest, TheUndoOfADeleteLeavesTheValues)
{
    Edit(m_Lamp, 9.0f);
    m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete", &m_World, &m_Notifications,
                                                                   std::vector<ECS::EntityHandle>{m_Lamp}));
    ASSERT_FALSE(m_World.IsValid(m_Lamp));
    const ECS::EntityHandle made = m_World.CreateEntity();
    m_World.AddComponentImmediate(made, Components::Light{});
    EXPECT_NE(made, m_Lamp) << "a new entity has the handle of the deleted one";
    m_Undo.Undo();
    ASSERT_EQ(m_World.GetComponent<Components::Light>(m_Lamp)->Intensity, 9.0f);
    EXPECT_EQ(ShowAndResetTheSameHandle(), 3.0f);
}

// Play keeps a snapshot of the edited scene, and the game can open another scene before Stop puts it back.
TEST_F(FirstShownValuesTest, StopBringsTheValuesOfTheEditedSceneBack)
{
    Editor::SceneDocumentManager& document = *m_Controller.GetDocument();
    Edit(m_Lamp, 9.0f);
    const Editor::SceneWorldSnapshot edited = document.CaptureWorldSnapshot();
    m_World.Clear();
    const ECS::EntityHandle played = m_World.CreateEntity();
    m_World.AddComponentImmediate(played, Components::Light{.Intensity = 50.0f});
    Show(played, false);
    Edit(played, 60.0f);
    EXPECT_EQ(Reset(played), 50.0f);

    ASSERT_TRUE(document.ApplyWorldSnapshot(edited));
    ASSERT_EQ(m_World.GetComponent<Components::Light>(m_Lamp)->Intensity, 9.0f);
    EXPECT_EQ(ShowAndResetTheSameHandle(), 3.0f);
}

// The game changes a lamp, a person selects it for the first time in Play, and Stop puts the lamp back.
TEST_F(FirstShownValuesTest, AResetAfterStopKeepsNoValueOfTheGame)
{
    Editor::SceneDocumentManager& document = *m_Controller.GetDocument();
    const Editor::SceneWorldSnapshot edited = document.CaptureWorldSnapshot();
    m_Lamp = Lamps().back();
    Edit(m_Lamp, 42.0f);
    Show(m_Lamp, false);
    ASSERT_TRUE(document.ApplyWorldSnapshot(edited));
    ASSERT_EQ(m_World.GetComponent<Components::Light>(m_Lamp)->Intensity, 3.0f);
    EXPECT_EQ(ShowAndResetTheSameHandle(), 3.0f) << "the reset wrote a value of the game into the edited scene";
}

// Without a play session nothing brings the scene before back, so its values need no memory.
TEST_F(FirstShownValuesTest, TheValuesOfASceneThatCannotComeBackGo)
{
    Editor::SceneDocumentManager& document = *m_Controller.GetDocument();
    const Editor::SceneWorldSnapshot first = document.CaptureWorldSnapshot();
    Open(WriteScene("Second", 10.0f));
    Show(Lamps().front());
    ASSERT_TRUE(document.ApplyWorldSnapshot(first));
    std::vector<std::uint8_t> values;
    EXPECT_FALSE(m_Values.Find(m_World, m_Lamp, kLight, values)) << "the values of a closed scene stay in memory";
}
