// The editor's words about a change of an object of a subscene, which a save of the open scene does not keep: the notice
// of SubsceneChangeWatch, once for each subscene, and the banner in the Inspector.

#include "InspectorLayoutFixture.h"
#include "SceneViewNoticeRecorder.h"
#include "TestTempDir.h"

#include "EditorChangeNotifications.h"
#include "Editor/Registries/EditorSceneCommands.h"
#include "InspectorRegistry.h"
#include "Scene/SubsceneChanges/SubsceneChangeNotice.h"
#include "Scene/SubsceneChanges/SubsceneChangeWatch.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UndoRedo/History/HistoryReplayScope.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneEntityTag.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

using namespace GameEngine;
using Editor::EditorChangeNotifications;
using ChangeKind = EditorChangeNotifications::ChangeKind;
using StructureChange = EditorChangeNotifications::StructureChange;

namespace
{

constexpr const char* kVillageNotice =
    "This object is part of another scene, village.scene. A save of the open scene does not keep a change of it. "
    "Make it in village.scene instead.";

// A scene with a crate, and with the subscene "village" that has a wall and the subscene "yard" with a well.
class SubsceneChange : public testing::Test
{
protected:
    void SetUp() override
    {
        Write("yard.scene", "[scene name=\"Yard\" version=1]\n[entity id=\"well\"]\nName.value = \"Well\"\n");
        Write("village.scene", "[scene name=\"Village\" version=1]\n[resource id=\"y\" path=\"yard.scene\"]\n"
                               "[entity id=\"wall\"]\nName.value = \"Wall\"\n[subscene id=\"yard\" source=\"y\"]\n");
        Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                            "[entity id=\"crate\"]\nName.value = \"Crate\"\n[subscene id=\"village\" source=\"v\"]\n");
        Editor::SubsceneChangeWatch::Get().Track(m_Notifications, [this] { return m_IsPlaying; });
        Open();
    }

    void TearDown() override
    {
        Editor::SubsceneChangeWatch::Get().Track(m_Notifications, {});
        Editor::EditorSceneCommands::Get().SetOpenSceneHandler(nullptr);
    }

    void Write(const char* file, const std::string& text)
    {
        std::ofstream(m_Directory.Path() / file, std::ios::binary) << text;
    }

    // Opens main.scene as the editor does: the new objects, then one change of the structure.
    void Open()
    {
        m_World.Clear();
        ASSERT_TRUE(Scene::ReadSceneInto(m_World, m_Directory.Path() / "main.scene", {}, {}));
        NotifyStructure();
        Editor::TestStubs::LastSceneViewNotice().clear();
    }

    ECS::EntityHandle Find(std::string_view id)
    {
        ECS::EntityHandle found{};
        m_World.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
            [&found, id](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
            {
                if (tag.View() == id)
                    found = entity;
            });
        return found;
    }

    void NotifyStructure(StructureChange change = StructureChange::Composition)
    {
        Editor::NotifyWorldStructure(&m_Notifications, &m_World, change);
    }

    void Rename(std::string_view id, ChangeKind kind = ChangeKind::Commit)
    {
        m_World.AddComponentImmediate(Find(id), Components::MakeName("New"));
        m_Notifications.NotifyComponentChange<Components::Name>(&m_World, Find(id), kind);
    }

    // The notice since the last call.
    static std::string TakeNotice()
    {
        return std::exchange(Editor::TestStubs::LastSceneViewNotice(), {});
    }

    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("SubsceneChange")};
    EditorChangeNotifications m_Notifications;
    ECS::World m_World;
    bool m_IsPlaying = false;
};

} // namespace

TEST_F(SubsceneChange, AnEditIsToldOnceForEachSubsceneUntilAnotherSceneOpens)
{
    Rename("village.wall");
    EXPECT_EQ(TakeNotice(), kVillageNotice);
    Rename("village.wall");
    EXPECT_EQ(TakeNotice(), "") << "each edit raises the notice again";

    Rename("village.yard.well");
    EXPECT_NE(TakeNotice().find("another scene, yard.scene."), std::string::npos) << "the innermost file has the well";

    Open();
    Rename("village.wall");
    EXPECT_EQ(TakeNotice(), kVillageNotice);
}

TEST_F(SubsceneChange, TheButtonOpensTheSceneOfTheObject)
{
    std::filesystem::path opened;
    Editor::EditorSceneCommands::Get().SetOpenSceneHandler([&opened](const std::filesystem::path& scene)
                                                           { opened = scene; });
    Rename("village.wall");
    const std::function<void()>& open = Editor::TestStubs::LastSceneViewNoticeAction().OnInvoke;
    ASSERT_TRUE(open);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNoticeAction().Label, "Open village.scene");
    open();
    EXPECT_EQ(opened.filename(), "village.scene");
}

// The event of a structure change names no object, so the watch finds the subscene that changed.
TEST_F(SubsceneChange, ADeleteAMoveAndASwitchAreTold)
{
    m_World.AddComponentImmediate(Find("village.wall"), ECS::Disabled{});
    NotifyStructure(StructureChange::EnableState);
    EXPECT_EQ(TakeNotice(), kVillageNotice);

    Open();
    m_World.AddComponentImmediate(Find("village.wall"), Components::Parent{Find("crate")});
    NotifyStructure();
    EXPECT_EQ(TakeNotice(), kVillageNotice);

    Open();
    m_World.DestroyEntityImmediate(Find("village.wall"));
    NotifyStructure();
    EXPECT_EQ(TakeNotice(), kVillageNotice);
}

TEST_F(SubsceneChange, WhatASaveKeepsAndWhatPlayUndoesIsNotTold)
{
    Rename("crate");
    m_World.AddComponentImmediate(Find("village"), ECS::Disabled{});
    NotifyStructure(StructureChange::EnableState);
    EXPECT_EQ(TakeNotice(), "") << "the scene file has the crate and the switch of the subscene";

    Rename("village.wall", ChangeKind::Preview);
    {
        const Editor::HistoryReplayScope replay{Editor::ReplayConsent{}};
        Rename("village.wall", ChangeKind::UndoRedo);
    }
    EXPECT_EQ(TakeNotice(), "") << "a drag is told at its end, and an undo is no new change";

    m_IsPlaying = true;
    Rename("village.wall");
    m_World.AddComponentImmediate(Find("village.wall"), ECS::Disabled{});
    NotifyStructure(StructureChange::EnableState);
    EXPECT_EQ(TakeNotice(), "") << "Stop takes back what the game did";
}

// The review after Stop runs the command of a change that the person keeps, and a command announces UndoRedo.
TEST_F(SubsceneChange, AChangeOfPlayThatThePersonKeepsIsTold)
{
    Rename("village.wall", ChangeKind::UndoRedo);
    EXPECT_EQ(TakeNotice(), kVillageNotice);
}

TEST_F(SubsceneChange, APartThatItsPrefabTakesAwayIsNotTold)
{
    m_World.AddComponentImmediate(Find("village.wall"), Components::PrefabInstance{});
    const ECS::EntityHandle leaf = m_World.CreateEntity();
    m_World.AddComponentImmediate(leaf, Components::MakeSceneEntityTag("village.wall.leaf"));
    NotifyStructure();
    m_World.DestroyEntityImmediate(leaf);
    NotifyStructure();
    EXPECT_EQ(TakeNotice(), "");
}

TEST_F(SubsceneChange, TheInspectorSaysItAboveTheComponentsOfTheObject)
{
    const auto textOf = [this](std::string_view id)
    {
        UIElement host;
        InspectorContext context{};
        context.Parent = &host;
        context.World = &m_World;
        context.Entity = Find(id);
        Editor::AddSubsceneChangeBanner(context);
        const auto* text = dynamic_cast<const Label*>(InspectorLayoutTesting::FindByClass(&host, "inspector-notice-text"));
        return text ? text->GetText() : std::string();
    };
    EXPECT_EQ(textOf("crate"), "");
    EXPECT_EQ(textOf("village"), "") << "the scene file has the subscene itself";
    EXPECT_EQ(textOf("village.wall"), kVillageNotice);
}
