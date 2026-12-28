// Undo steps and the Play snapshot keep component bytes across a hot reload. Each test stores values, changes the
// component's layout, and restores: the values come back by field name, for a layout of another size and for one of
// the same size with its fields swapped. The last tests store and restore a component whose module is not loaded.

#include "ComponentRelayoutFixture.h"
#include "EngineLogCapture.h"

#include "Components/Name.h"
#include "Components/Rendering/PostProcessEffects/BloomEffect.h"
#include "Components/Rendering/PostProcessEffects/VignetteEffect.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Editor/Entities/ComponentRemoval.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"
#include "Inspectors/InspectorComponent/ComponentTitle.h"
#include "PlayMode/PlayModeManager.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/WorldSnapshotCommand.h"
#include "ScopedGameModule.h"
#include "TestTempDir.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using ECS::Test::RelayoutComponent;

namespace
{
struct LayoutCase
{
    const char* Name;
    RelayoutComponent::Fields NewFields;
    // The values Health = `health` and Armor = `armor` in NewFields order.
    std::vector<float> (*Expected)(float health, float armor);
};

// The apply of a kept line reads the assets of the engine.
void StartEngine()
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

class StoredComponentLayoutTest : public ::testing::TestWithParam<LayoutCase>
{
  protected:
    void SetUp() override
    {
        m_Entity = m_World.CreateEntity();
        ASSERT_TRUE(m_Stats.Set(m_World, m_Entity, {10.0f, 20.0f}));
    }

    void Reload() { m_Stats.Relayout(m_World, GetParam().NewFields); }
    std::vector<float> Values() const { return m_Stats.Get(m_World, m_Entity); }

    // The scene line "`field` = `text`" of the component, as the world keeps it.
    ECS::PreservedField LineOf(std::string field, std::string text) const
    {
        ECS::PreservedField line;
        line.Component = ECS::ComponentRegistry::GetComponentInfo(m_Stats.Id())->Name;
        line.Field = std::move(field);
        line.RawText = std::move(text);
        line.TypeId = m_Stats.Id();
        return line;
    }

    // Keeps the line "Armor = @@", which a load could not read.
    void KeepArmorLine()
    {
        ECS::PreservedField line = LineOf("Armor", "@@");
        line.FieldSize = sizeof(float);
        ASSERT_TRUE(ECS::CapturePreservedFieldBytes(m_World, m_Entity, line, line.FallbackBytes));
        m_World.GetUnresolvedComponents().AddField(m_Entity, std::move(line));
    }

    // Whether a save writes the line "Armor = @@": the world keeps it, and it compares the bytes of Armor.
    bool HoldsArmorLine() const
    {
        const std::vector<ECS::PreservedField>* lines = m_World.TryGetUnresolvedComponents()->FieldsFor(m_Entity);
        return lines && lines->size() == 1 && lines->front().RawText == "@@" &&
               !ECS::IsPreservedFieldSuperseded(m_World, m_Entity, lines->front());
    }

    // Keeps the line "Stamina = 7", which waits for a field of its name.
    void KeepStaminaLine()
    {
        ECS::PreservedField line = LineOf("Stamina", "7");
        line.AwaitsField = true;
        m_World.GetUnresolvedComponents().AddField(m_Entity, std::move(line));
    }

    // Reload, with the field Stamina at the end.
    void ReloadWithStamina()
    {
        RelayoutComponent::Fields fields = GetParam().NewFields;
        fields.push_back({"Stamina"});
        m_Stats.Relayout(m_World, fields);
    }

    static std::vector<float> Expected(float health, float armor) { return GetParam().Expected(health, armor); }

    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    Editor::UndoRedoService m_Undo;
    RelayoutComponent m_Stats = RelayoutComponent::OfAModule(
        std::string("StoredLayoutTest::") + ::testing::UnitTest::GetInstance()->current_test_info()->name(),
        {{"Health"}, {"Armor"}});
    ECS::EntityHandle m_Entity{};
};
} // namespace

TEST_P(StoredComponentLayoutTest, AFieldEditUndoesAndRedoes)
{
    auto edit = m_Undo.BeginInteractiveEdit(
        "Set Stats",
        Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&m_World, {m_Entity}, m_Stats.Id(), &m_Notifications));
    ASSERT_TRUE(m_Stats.Set(m_World, m_Entity, {11.0f, 21.0f}));
    edit.Commit();
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);

    Reload();
    m_Undo.Undo();
    EXPECT_EQ(Values(), Expected(10.0f, 20.0f));
    m_Undo.Redo();
    EXPECT_EQ(Values(), Expected(11.0f, 21.0f));
}

TEST_P(StoredComponentLayoutTest, ADragOpenAcrossTheReloadUndoesToItsStart)
{
    auto edit = m_Undo.BeginInteractiveEdit(
        "Drag Stats",
        Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&m_World, {m_Entity}, m_Stats.Id(), &m_Notifications));
    Reload();
    ASSERT_TRUE(m_Stats.Set(m_World, m_Entity, Expected(11.0f, 21.0f)));
    edit.Commit();
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);

    m_Undo.Undo();
    EXPECT_EQ(Values(), Expected(10.0f, 20.0f));
    m_Undo.Redo();
    EXPECT_EQ(Values(), Expected(11.0f, 21.0f));
}

TEST_P(StoredComponentLayoutTest, ADragThatChangesNothingAcrossTheReloadIsNoStep)
{
    auto edit = m_Undo.BeginInteractiveEdit(
        "Drag Stats",
        Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&m_World, {m_Entity}, m_Stats.Id(), &m_Notifications));
    Reload();
    edit.Commit();
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}

TEST_P(StoredComponentLayoutTest, AnEditOfSeveralComponentsUndoesAndRedoes)
{
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(m_World, m_Entity, &m_Undo, &m_Notifications, "Set Stats", [&] {
        return m_Stats.Set(m_World, m_Entity, {11.0f, 21.0f});
    }));

    Reload();
    m_Undo.Undo();
    EXPECT_EQ(Values(), Expected(10.0f, 20.0f));
    m_Undo.Redo();
    EXPECT_EQ(Values(), Expected(11.0f, 21.0f));
}

TEST_P(StoredComponentLayoutTest, ARemovedComponentComesBack)
{
    Editor::CommitComponentRemoval(m_World, &m_Undo, &m_Notifications, m_Entity, m_Stats.Id(), "Remove Stats");
    ASSERT_TRUE(Values().empty());

    Reload();
    m_Undo.Undo();
    EXPECT_EQ(Values(), Expected(10.0f, 20.0f));
}

TEST_P(StoredComponentLayoutTest, ARemovedComponentComesBackWithTheLineThatTheLoadCouldNotRead)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ASSERT_NO_FATAL_FAILURE(KeepArmorLine());
    Editor::CommitComponentRemoval(m_World, &m_Undo, &m_Notifications, m_Entity, m_Stats.Id(), "Remove Stats");
    ASSERT_FALSE(HoldsArmorLine());

    Reload();
    m_Undo.Undo();
    EXPECT_TRUE(HoldsArmorLine());
    m_Undo.Redo();
    ASSERT_TRUE(m_Stats.Set(m_World, m_Entity, Expected(10.0f, 20.0f)));
    EXPECT_FALSE(HoldsArmorLine()) << "a new component has the line of the removed one";
}

// A line waits for a field of its name. A reload adds the field while the component is removed: the undo gives the
// field the value of the line.
TEST_P(StoredComponentLayoutTest, ARemovedComponentTakesTheLineWhoseFieldCameWhileItWasAway)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    KeepStaminaLine();
    Editor::CommitComponentRemoval(m_World, &m_Undo, &m_Notifications, m_Entity, m_Stats.Id(), "Remove Stats");
    ReloadWithStamina();

    m_Undo.Undo();
    ASSERT_FALSE(Values().empty());
    EXPECT_EQ(Values().back(), 7.0f);
    EXPECT_TRUE(m_World.GetUnresolvedComponents().FieldsEmpty());
}

// One edit takes the line only, and accepts the value that the field fell back to. Another one takes the component.
TEST_P(StoredComponentLayoutTest, AnEditOfSeveralComponentsGivesTheLineBackThatItTook)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ASSERT_NO_FATAL_FAILURE(KeepArmorLine());
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(m_World, m_Entity, &m_Undo, &m_Notifications, "Accept Armor", [&] {
        return m_World.GetUnresolvedComponents().DiscardField(m_Entity, m_Stats.Id(), "Armor");
    }));
    m_Undo.Undo();
    ASSERT_TRUE(HoldsArmorLine());
    m_Undo.Redo();
    EXPECT_FALSE(HoldsArmorLine()) << "the redo accepts the value again";
    m_Undo.Undo();
    ASSERT_TRUE(HoldsArmorLine());
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(m_World, m_Entity, &m_Undo, &m_Notifications, "Remove Stats", [&] {
        return m_World.RemoveComponentByTypeIdImmediate(m_Entity, m_Stats.Id());
    }));

    Reload();
    m_Undo.Undo();
    EXPECT_EQ(Values(), Expected(10.0f, 20.0f));
    EXPECT_TRUE(HoldsArmorLine());
}

// Two edits of Armor give the line another value to compare. The line comes back with the component, and the undo of
// both edits makes it stand again.
TEST_P(StoredComponentLayoutTest, ALineWhoseFieldWasEditedBeforeTheRemovalStandsAfterTheUndoOfTheEdits)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ASSERT_NO_FATAL_FAILURE(KeepArmorLine());
    auto edit = m_Undo.BeginInteractiveEdit(
        "Set Armor",
        Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&m_World, {m_Entity}, m_Stats.Id(), &m_Notifications));
    ASSERT_TRUE(m_Stats.Set(m_World, m_Entity, {10.0f, 21.0f}));
    edit.Commit();
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(m_World, m_Entity, &m_Undo, &m_Notifications, "Set Armor", [&] {
        return m_Stats.Set(m_World, m_Entity, {10.0f, 22.0f});
    }));
    Editor::CommitComponentRemoval(m_World, &m_Undo, &m_Notifications, m_Entity, m_Stats.Id(), "Remove Stats");
    ASSERT_EQ(m_Undo.GetUndoCount(), 3u);

    m_Undo.Undo();
    EXPECT_FALSE(HoldsArmorLine()) << "the edited value is the truth";
    m_Undo.Undo();
    m_Undo.Undo();
    EXPECT_TRUE(HoldsArmorLine());
}

// The edited value goes to the line of its field, and the old text does not come back in its place.
TEST_P(StoredComponentLayoutTest, AnEditedValueComesBackAsTheLineWhenTheFieldLeft)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ASSERT_NO_FATAL_FAILURE(KeepArmorLine());
    ASSERT_TRUE(m_Stats.Set(m_World, m_Entity, {10.0f, 21.0f}));
    Editor::CommitComponentRemoval(m_World, &m_Undo, &m_Notifications, m_Entity, m_Stats.Id(), "Remove Stats");
    m_Stats.Relayout(m_World, {{"Health"}});

    m_Undo.Undo();
    EXPECT_EQ(Values(), (std::vector<float>{10.0f}));
    const ECS::PreservedField* line =
        m_World.GetUnresolvedComponents().FindAwaitedField(m_Entity, m_Stats.Id(), "Armor");
    ASSERT_NE(line, nullptr);
    EXPECT_EQ(line->RawText, "21");
}

TEST_P(StoredComponentLayoutTest, ARefusedEditGivesTheLineBackThatItTook)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ASSERT_NO_FATAL_FAILURE(KeepArmorLine());
    EXPECT_FALSE(Editor::CommitEntityComponentsEdit(m_World, m_Entity, &m_Undo, &m_Notifications, "Refused", [&] {
        EXPECT_TRUE(m_World.GetUnresolvedComponents().DiscardField(m_Entity, m_Stats.Id(), "Armor"));
        return false;
    }));
    EXPECT_TRUE(HoldsArmorLine());
}

// One step removes Stats and then a WorldTransform. At the redo a Transform requires the WorldTransform, so its removal
// fails, and Stats comes back with its line.
TEST(StoredComponentLinesTest, ARedoThatFailsHalfWayGivesTheRemovedLineBack)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    const ECS::ComponentTypeId worldTransform = ECS::GetComponentTypeId<Components::WorldTransform>();
    // An edit writes in the order of the type ids, and the id of a component is the hash of its name.
    std::string name;
    for (int index = 0; name.empty() || Hashing::Fnv1a64(name) >= worldTransform; ++index)
        name = "StoredLinesTest::HalfWay" + std::to_string(index);
    const RelayoutComponent stats(name, {{"Armor"}});
    ASSERT_LT(stats.Id(), worldTransform);
    const ECS::EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {20.0f}));
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    ECS::PreservedField line;
    line.Component = ECS::ComponentRegistry::GetComponentInfo(stats.Id())->Name;
    line.Field = "Armor";
    line.RawText = "@@";
    line.TypeId = stats.Id();
    line.FieldSize = sizeof(float);
    line.FallbackBytes = RelayoutComponent::Bytes({20.0f});
    world.GetUnresolvedComponents().AddField(entity, line);
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, entity, &undo, &notifications, "Remove Both", [&] {
        return world.RemoveComponentByTypeIdImmediate(entity, stats.Id()) &&
               world.RemoveComponentByTypeIdImmediate(entity, worldTransform);
    }));
    undo.Undo();
    ASSERT_NE(world.GetUnresolvedComponents().FieldsFor(entity), nullptr);
    world.AddComponentImmediate(entity, Components::Transform{});

    undo.Redo();
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{20.0f}));
    const std::vector<ECS::PreservedField>* lines = world.GetUnresolvedComponents().FieldsFor(entity);
    ASSERT_NE(lines, nullptr);
    EXPECT_EQ(lines->front().RawText, "@@");
}

// The effects belong to the Volume, so one step removes them with it and brings them back.
TEST(StoredComponentLinesTest, ARemovedVolumeComesBackWithItsEffects)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::PostProcessVolume volume;
    volume.Priority = 3;
    Components::BloomEffect bloom;
    bloom.Threshold = 2.0f;
    Components::VignetteEffect vignette;
    vignette.Intensity = 0.5f;
    world.AddComponentImmediate(entity, volume);
    world.AddComponentImmediate(entity, bloom);
    world.AddComponentImmediate(entity, vignette);
    Editor::CommitComponentRemoval(world, &undo, &notifications, entity,
                                   ECS::GetComponentTypeId<Components::PostProcessVolume>(), "Remove Volume");
    const auto expectAll = [&](bool present)
    {
        EXPECT_EQ(world.HasComponent<Components::PostProcessVolume>(entity), present);
        EXPECT_EQ(world.HasComponent<Components::BloomEffect>(entity), present);
        EXPECT_EQ(world.HasComponent<Components::VignetteEffect>(entity), present);
    };
    expectAll(false);
    undo.Undo();
    expectAll(true);
    undo.Redo();
    expectAll(false);
    undo.Undo();
    expectAll(true);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(world.GetComponent<Components::PostProcessVolume>(entity)->Priority, 3);
    EXPECT_EQ(world.GetComponent<Components::BloomEffect>(entity)->Threshold, 2.0f);
    EXPECT_EQ(world.GetComponent<Components::VignetteEffect>(entity)->Intensity, 0.5f);
}

// The entity has a line that the load could not read, a line whose field a reload brings while the entity is deleted,
// and a component that no module has. The step owns them while the entity is deleted. Each undo gives them back, with
// the value that the Inspector gave the unknown component since.
TEST_P(StoredComponentLayoutTest, ADeletedEntityComesBackWithItsKeptSceneData)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ASSERT_NO_FATAL_FAILURE(KeepArmorLine());
    KeepStaminaLine();
    m_World.GetUnresolvedComponents().Add(m_Entity, {"NoModuleHasThis", {{"Height", "2"}}, {}});
    m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
        "Delete", &m_World, &m_Notifications, std::vector<ECS::EntityHandle>{m_Entity}));
    EXPECT_TRUE(m_World.GetUnresolvedComponents().FieldsEmpty());
    EXPECT_TRUE(m_World.GetUnresolvedComponents().Map().empty());
    ReloadWithStamina();

    for (const std::string height : {"2", "5"})
    {
        SCOPED_TRACE(height);
        m_Undo.Undo();
        EXPECT_TRUE(HoldsArmorLine());
        ASSERT_FALSE(Values().empty());
        EXPECT_EQ(Values().back(), 7.0f) << "Stamina";
        const auto& unknown = m_World.GetUnresolvedComponents().Map();
        ASSERT_EQ(unknown.count(m_Entity), 1u);
        EXPECT_EQ(unknown.at(m_Entity).front().Props.front().second, height);
        ASSERT_TRUE(m_World.GetUnresolvedComponents().SetPropText(m_Entity, "NoModuleHasThis", "Height", "5"));
        m_Undo.Redo();
        ASSERT_FALSE(m_World.IsValid(m_Entity));
    }
}

// A reload takes Armor away while the entity is deleted. The text waits for the field, so a save writes it.
TEST_P(StoredComponentLayoutTest, ADeletedEntityComesBackWithTheLineWhoseFieldLeft)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ASSERT_NO_FATAL_FAILURE(KeepArmorLine());
    m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
        "Delete", &m_World, &m_Notifications, std::vector<ECS::EntityHandle>{m_Entity}));
    m_Stats.Relayout(m_World, {{"Health"}});

    m_Undo.Undo();
    const ECS::PreservedField* line =
        m_World.GetUnresolvedComponents().FindAwaitedField(m_Entity, m_Stats.Id(), "Armor");
    ASSERT_NE(line, nullptr);
    EXPECT_EQ(line->RawText, "@@");
}

// The entity has no kept data at the delete. After the undo a reload brings the field of a new line, and the line applies.
TEST_P(StoredComponentLayoutTest, ARedoneDeleteKeepsTheValueThatAReloadGaveAfterTheUndo)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
        "Delete", &m_World, &m_Notifications, std::vector<ECS::EntityHandle>{m_Entity}));
    m_Undo.Undo();
    KeepStaminaLine();
    ReloadWithStamina();
    (void)Scene::ResolveKeptComponents(m_World);
    ASSERT_TRUE(m_World.GetUnresolvedComponents().FieldsEmpty());

    m_Undo.Redo();
    m_Undo.Undo();
    ASSERT_FALSE(Values().empty());
    EXPECT_EQ(Values().back(), 7.0f);
}

// The entity has no kept data at the delete, and gets a line after the undo without a reload.
TEST_P(StoredComponentLayoutTest, ARedoneDeleteKeepsTheLineThatCameAfterTheUndo)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
        "Delete", &m_World, &m_Notifications, std::vector<ECS::EntityHandle>{m_Entity}));
    m_Undo.Undo();
    ASSERT_NO_FATAL_FAILURE(KeepArmorLine());

    m_Undo.Redo();
    EXPECT_TRUE(m_World.GetUnresolvedComponents().FieldsEmpty());
    m_Undo.Undo();
    EXPECT_TRUE(HoldsArmorLine());
}

TEST_P(StoredComponentLayoutTest, ADeletedEntityComesBack)
{
    m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
        "Delete", &m_World, &m_Notifications, std::vector<ECS::EntityHandle>{m_Entity}));
    m_World.ProcessCommands();
    ASSERT_FALSE(m_World.IsValid(m_Entity));

    Reload();
    m_Undo.Undo();
    m_World.ProcessCommands();
    EXPECT_EQ(Values(), Expected(10.0f, 20.0f));
}

TEST_P(StoredComponentLayoutTest, APasteUndoesAndRedoes)
{
    ASSERT_TRUE(Editor::CommitComponentPaste(m_World, &m_Undo, &m_Notifications, m_Entity, "Paste Stats",
                                             {{m_Stats.Id(), RelayoutComponent::Bytes({11.0f, 21.0f})}}, nullptr,
                                             nullptr)
                    .Pasted);
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    ASSERT_EQ(Values(), (std::vector<float>{11.0f, 21.0f}));

    Reload();
    m_Undo.Undo();
    EXPECT_EQ(Values(), Expected(10.0f, 20.0f));
    m_Undo.Redo();
    EXPECT_EQ(Values(), Expected(11.0f, 21.0f));
}

TEST_P(StoredComponentLayoutTest, AWholeWorldStepUndoesAndRedoes)
{
    std::vector<std::uint8_t> before = m_World.SerializeWorld();
    ASSERT_TRUE(m_Stats.Set(m_World, m_Entity, {11.0f, 21.0f}));
    m_Undo.Execute(std::make_unique<Editor::WorldSnapshotCommand>("Revert File", &m_World, &m_Notifications,
                                                                  std::move(before), m_World.SerializeWorld()));

    Reload();
    m_Undo.Undo();
    EXPECT_EQ(Values(), Expected(10.0f, 20.0f));
    m_Undo.Redo();
    EXPECT_EQ(Values(), Expected(11.0f, 21.0f));
}

// A line waits for a field of its name. A reload adds the field after the step: the undo gives the field the value.
TEST_P(StoredComponentLayoutTest, AWholeWorldStepAppliesALineWhoseFieldCameSince)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    KeepStaminaLine();
    std::vector<std::uint8_t> before = m_World.SerializeWorld();
    ASSERT_TRUE(m_World.RemoveComponentByTypeIdImmediate(m_Entity, m_Stats.Id()));
    m_Undo.Execute(std::make_unique<Editor::WorldSnapshotCommand>("Revert File", &m_World, &m_Notifications,
                                                                  std::move(before), m_World.SerializeWorld()));
    ReloadWithStamina();

    m_Undo.Undo();
    ASSERT_FALSE(Values().empty());
    EXPECT_EQ(Values().back(), 7.0f);
    EXPECT_TRUE(m_World.GetUnresolvedComponents().FieldsEmpty());
}

TEST_P(StoredComponentLayoutTest, StopRestoresTheValuesFromBeforePlay)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    const ECS::EntityHandle entity = world->CreateEntity();
    ASSERT_TRUE(m_Stats.Set(*world, entity, {10.0f, 20.0f}));
    Editor::PlayModeManager play;
    play.SetUndoRedo(&m_Undo);
    play.SetWorld(world);

    play.EnterPlayMode();
    ASSERT_EQ(play.GetState(), Editor::PlayModeState::Play);
    m_Stats.Relayout(*world, GetParam().NewFields);
    ASSERT_TRUE(m_Stats.Set(*world, entity, Expected(1.0f, 2.0f)));
    play.ExitPlayMode();

    ASSERT_EQ(play.GetState(), Editor::PlayModeState::Edit);
    EXPECT_EQ(m_Stats.Get(*world, entity), Expected(10.0f, 20.0f));
    world->Clear();
}

// One undo step over two entities. Their component has no scene line that could keep the removed Armor: the log names
// it once for each undo, not once for each entity.
TEST(StoredComponentLossTest, AnUndoOverSeveralEntitiesNamesALostValueOnce)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    RelayoutComponent stats("StoredLossTest::Stats", {{"Health"}, {"Armor"}});
    ECS::ComponentFieldRegistry::SetComponentDoNotSerialize(stats.Id());
    const std::vector<ECS::EntityHandle> entities{world.CreateEntity(), world.CreateEntity()};
    for (const ECS::EntityHandle entity : entities)
        ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    auto edit = undo.BeginInteractiveEdit(
        "Set Stats",
        Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&world, entities, stats.Id(), &notifications));
    for (const ECS::EntityHandle entity : entities)
        ASSERT_TRUE(stats.Set(world, entity, {11.0f, 21.0f}));
    edit.Commit();
    undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete", &world, &notifications, entities));
    world.ProcessCommands();
    ASSERT_EQ(undo.GetUndoCount(), 2u);
    stats.Relayout(world, {{"Health"}});
    ECS::ComponentFieldRegistry::SetComponentDoNotSerialize(stats.Id()); // the reloaded code has the mark too

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    undo.Undo();
    world.ProcessCommands();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "without the stored value of 'Armor'"), 1u) << "the delete";
    EXPECT_EQ(stats.Get(world, entities[1]), (std::vector<float>{11.0f}));

    undo.Undo();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "without the stored value of 'Armor'"), 2u) << "the field edit";
    EXPECT_EQ(stats.Get(world, entities[1]), (std::vector<float>{10.0f}));
}

namespace
{
// An entity with Health = 10 and Armor = 5, and what an undo step needs. A component stays registered after its test,
// so each test gives its component a name that differs after the last "::".
struct StepScene
{
    explicit StepScene(std::string name)
        : Stats(RelayoutComponent::OfAModule(std::move(name), {{"Health"}, {"Armor"}}))
    {
        EXPECT_TRUE(Stats.Set(World, Entity, {10.0f, 5.0f}));
    }

    ECS::World World;
    Editor::EditorChangeNotifications Notifications;
    Editor::UndoRedoService Undo;
    RelayoutComponent Stats;
    ECS::EntityHandle Entity = World.CreateEntity();

    // The text of the line that waits for Armor; empty without a line.
    std::string ArmorLine()
    {
        const ECS::PreservedField* line =
            World.GetUnresolvedComponents().FindAwaitedField(Entity, Stats.Id(), "Armor");
        return line ? line->RawText : std::string();
    }

    // A reload of the module, as the editor runs it.
    void Reload(const RelayoutComponent::Fields& fields)
    {
        Stats.Relayout(World, fields, &Scene::MigrateLayoutKeepingValues);
        (void)Scene::ResolveKeptComponents(World);
    }
};

// The kinds of undo steps that store component bytes. Each one gives Health and Armor the `values`.
void EditTheField(StepScene& scene, const std::vector<float>& values)
{
    auto edit = scene.Undo.BeginInteractiveEdit(
        "Set Stats", Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&scene.World, {scene.Entity},
                                                                         scene.Stats.Id(), &scene.Notifications));
    ASSERT_TRUE(scene.Stats.Set(scene.World, scene.Entity, values));
    edit.Commit();
}

void EditSeveralComponents(StepScene& scene, const std::vector<float>& values)
{
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(
        scene.World, scene.Entity, &scene.Undo, &scene.Notifications, "Set Stats",
        [&] { return scene.Stats.Set(scene.World, scene.Entity, values); }));
}

void PasteTheComponent(StepScene& scene, const std::vector<float>& values)
{
    ASSERT_TRUE(Editor::CommitComponentPaste(scene.World, &scene.Undo, &scene.Notifications, scene.Entity,
                                             "Paste Stats", {{scene.Stats.Id(), RelayoutComponent::Bytes(values)}},
                                             nullptr, nullptr)
                    .Pasted);
}

void RestoreTheWorld(StepScene& scene, const std::vector<float>& values)
{
    std::vector<std::uint8_t> before = scene.World.SerializeWorld();
    ASSERT_TRUE(scene.Stats.Set(scene.World, scene.Entity, values));
    scene.Undo.Execute(std::make_unique<Editor::WorldSnapshotCommand>(
        "Revert File", &scene.World, &scene.Notifications, std::move(before), scene.World.SerializeWorld()));
}

// Keeps the line "Armor = @@", which a load could not read. The field has the value that it has now in its place.
void KeepUnreadArmor(StepScene& scene)
{
    ECS::PreservedField line;
    line.Component = ECS::ComponentRegistry::GetComponentInfo(scene.Stats.Id())->Name;
    line.Field = "Armor";
    line.RawText = "@@";
    line.TypeId = scene.Stats.Id();
    line.FieldSize = sizeof(float);
    ASSERT_TRUE(ECS::CapturePreservedFieldBytes(scene.World, scene.Entity, line, line.FallbackBytes));
    scene.World.GetUnresolvedComponents().AddField(scene.Entity, std::move(line));
}

// Whether a save writes the line "Armor = @@".
bool KeepsUnreadArmor(StepScene& scene)
{
    const std::vector<ECS::PreservedField>* lines = scene.World.GetUnresolvedComponents().FieldsFor(scene.Entity);
    return lines && lines->front().RawText == "@@" &&
           !ECS::IsPreservedFieldSuperseded(scene.World, scene.Entity, lines->front());
}

struct StepCase
{
    const char* Name;
    void (*Commit)(StepScene&, const std::vector<float>& values);
};

class StoredValueLineTest : public ::testing::TestWithParam<StepCase>
{
};
} // namespace

// A reload takes Armor away after an edit, and another reload changes the layout again. Each undo and redo gives the
// line of Armor the value of its step, and the field has that value when it is back.
TEST_P(StoredValueLineTest, AnUndoGivesTheLineOfAFieldThatLeftTheStoredValue)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    StepScene scene(std::string("StoredValueLine") + GetParam().Name);
    ASSERT_NO_FATAL_FAILURE(GetParam().Commit(scene, {10.0f, 9.0f}));
    ASSERT_EQ(scene.Undo.GetUndoCount(), 1u);

    scene.Reload({{"Health"}});
    ASSERT_EQ(scene.ArmorLine(), "9");
    scene.Undo.Undo();
    EXPECT_EQ(scene.ArmorLine(), "5");
    scene.Undo.Redo();
    EXPECT_EQ(scene.ArmorLine(), "9");

    scene.Reload({{"Health"}, {"Speed"}});
    scene.Undo.Undo();
    EXPECT_EQ(scene.ArmorLine(), "5") << "the layout of the step is not the last one";
    scene.Reload({{"Armor"}, {"Health"}});
    EXPECT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{5.0f, 10.0f}));
    EXPECT_EQ(scene.ArmorLine(), "");
}

// The user gives Armor a value, and then the value that it had. The old text does not come back into the scene with that
// value, but with the undo of both steps.
TEST(KeptLineOfAStepTest, AStepEndsTheLineThatItReplacesAndItsUndoGivesItBack)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    for (const StepCase& step : {StepCase{"Field", &EditTheField}, StepCase{"Components", &EditSeveralComponents},
                                 StepCase{"Paste", &PasteTheComponent}})
    {
        SCOPED_TRACE(step.Name);
        StepScene scene(std::string("KeptLineOfAStep") + step.Name);
        ASSERT_NO_FATAL_FAILURE(KeepUnreadArmor(scene));
        ASSERT_NO_FATAL_FAILURE(step.Commit(scene, {10.0f, 9.0f}));
        EXPECT_FALSE(KeepsUnreadArmor(scene));
        ASSERT_NO_FATAL_FAILURE(step.Commit(scene, {10.0f, 5.0f}));
        EXPECT_FALSE(KeepsUnreadArmor(scene)) << "the value that the user chose is lost";
        ASSERT_EQ(scene.Undo.GetUndoCount(), 2u);
        scene.Undo.Undo();
        EXPECT_FALSE(KeepsUnreadArmor(scene));
        scene.Undo.Undo();
        EXPECT_TRUE(KeepsUnreadArmor(scene));
        scene.Undo.Redo();
        scene.Undo.Redo();
        EXPECT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{10.0f, 5.0f}));
        EXPECT_FALSE(KeepsUnreadArmor(scene));
    }
}

// An edit of another field of the component leaves the line as it is, and the two steps have no line in them.
TEST(KeptLineOfAStepTest, AStepOfAnotherFieldKeepsTheLine)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    StepScene scene("KeptLineOfAnotherField");
    ASSERT_NO_FATAL_FAILURE(KeepUnreadArmor(scene));
    ASSERT_NO_FATAL_FAILURE(EditTheField(scene, {11.0f, 5.0f}));
    ASSERT_NO_FATAL_FAILURE(EditSeveralComponents(scene, {12.0f, 5.0f}));
    EXPECT_TRUE(KeepsUnreadArmor(scene));
    scene.Undo.Undo();
    scene.Undo.Undo();
    EXPECT_TRUE(KeepsUnreadArmor(scene));
    scene.Undo.Redo();
    scene.Undo.Redo();
    EXPECT_TRUE(KeepsUnreadArmor(scene));
}

// Pastes `values` over the Stats of `scene`.
static Editor::ComponentPasteResult PasteStats(StepScene& scene, const std::vector<float>& values)
{
    return Editor::CommitComponentPaste(scene.World, &scene.Undo, &scene.Notifications, scene.Entity, "Paste Stats",
                                        {{scene.Stats.Id(), RelayoutComponent::Bytes(values)}}, nullptr, nullptr);
}

// The text of the scene file that a save of `scene` writes, in lower case.
static std::string SavedText(StepScene& scene)
{
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("KeptLineOfAPaste"));
    const Scene::SceneIOResult saved = Scene::WriteSceneFile(scene.World, folder.Path() / "Saved.scene");
    EXPECT_TRUE(saved) << (saved.Error ? saved.Error->message : std::string());
    return ToLowerAscii(saved.WrittenText);
}

// A paste gives Armor the value that it has, and Health another one. The text of Armor stays, and nothing says that it
// is gone.
TEST(KeptLineOfAStepTest, APasteOfTheValueThatTheFieldHasKeepsTheLine)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    StepScene scene("KeptLineOfAPaste");
    ASSERT_NO_FATAL_FAILURE(KeepUnreadArmor(scene));
    const Editor::ComponentPasteResult result = PasteStats(scene, {12.0f, 5.0f});
    ASSERT_TRUE(result.Pasted) << result.Notice;
    EXPECT_EQ(result.ReplacedTexts, "");
    const std::string saved = SavedText(scene);
    EXPECT_NE(saved.find(".armor = @@\n"), std::string::npos) << saved;
    EXPECT_NE(saved.find(".health = 12\n"), std::string::npos) << saved;
}

// A paste gives Armor another value. The notice names the field and its text, and one undo brings the text back, also in
// the saved file. A line without a byte range is one of a hand-written scene format.
TEST(KeptLineOfAStepTest, APasteOfAnotherValueNamesTheTextThatItReplacesAndOneUndoBringsItBack)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    for (const bool hasByteRange : {true, false})
    {
        SCOPED_TRACE(hasByteRange ? "a line with a byte range" : "a line without a byte range");
        StepScene scene(hasByteRange ? "KeptLineOfAChange" : "KeptTextOfAChange");
        ASSERT_NO_FATAL_FAILURE(KeepUnreadArmor(scene));
        if (!hasByteRange)
        {
            ECS::UnresolvedComponentStore& store = scene.World.GetUnresolvedComponents();
            ECS::PreservedField line = store.FieldsFor(scene.Entity)->front();
            ASSERT_TRUE(store.DiscardField(scene.Entity, line.TypeId, line.Field));
            line.FieldSize = 0;
            line.FallbackText = "5";
            ASSERT_TRUE(scene.World.CaptureComponentBytes(scene.Entity, line.TypeId, line.FallbackBytes));
            store.AddField(scene.Entity, std::move(line));
        }
        ASSERT_NE(SavedText(scene).find(".armor = @@\n"), std::string::npos) << SavedText(scene);

        const Editor::ComponentPasteResult result = PasteStats(scene, {10.0f, 9.0f});
        ASSERT_TRUE(result.Pasted) << result.Notice;
        EXPECT_EQ(result.Notice, "") << "the paste left nothing out";
        EXPECT_NE(result.ReplacedTexts.find(".Armor = @@."), std::string::npos) << result.ReplacedTexts;
        const std::string pasted = SavedText(scene);
        EXPECT_NE(pasted.find(".armor = 9\n"), std::string::npos) << pasted;
        EXPECT_EQ(pasted.find("@@"), std::string::npos) << pasted;

        ASSERT_EQ(scene.Undo.GetUndoCount(), 1u);
        scene.Undo.Undo();
        const std::string undone = SavedText(scene);
        EXPECT_NE(undone.find(".armor = @@\n"), std::string::npos) << undone;
        scene.Undo.Redo();
        EXPECT_EQ(SavedText(scene).find("@@"), std::string::npos) << SavedText(scene);
    }
}

// A reload changes only the letter case of the name Armor. The undo gives the field its old value at once, and no line
// waits that a later reload would write over a later edit.
TEST_P(StoredValueLineTest, AnUndoReachesAFieldWhoseNameChangedItsLetterCase)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    StepScene scene(std::string("StoredValueCase") + GetParam().Name);
    ASSERT_NO_FATAL_FAILURE(GetParam().Commit(scene, {10.0f, 9.0f}));
    scene.Reload({{"Health"}, {"armor"}});
    ASSERT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{10.0f, 9.0f}));

    scene.Undo.Undo();
    EXPECT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{10.0f, 5.0f}));
    EXPECT_EQ(scene.ArmorLine(), "");
    ASSERT_TRUE(scene.Stats.Set(scene.World, scene.Entity, {10.0f, 12.0f}));
    scene.Reload({{"armor"}, {"Health"}});
    EXPECT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{12.0f, 10.0f}))
        << "the reload wrote an old value over the last edit";
}

// The load could not read the text of Armor. A reload takes Armor away after an edit of Health: the undo of that edit
// leaves the text.
TEST_P(StoredValueLineTest, AnUndoOfAnotherFieldLeavesTheTextThatTheLoadCouldNotRead)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    StepScene scene(std::string("StoredValueText") + GetParam().Name);
    ECS::PreservedField line;
    line.Component = ECS::ComponentRegistry::GetComponentInfo(scene.Stats.Id())->Name;
    line.Field = "Armor";
    line.RawText = "@@";
    line.TypeId = scene.Stats.Id();
    line.FieldSize = sizeof(float);
    line.FallbackBytes = RelayoutComponent::Bytes({5.0f});
    scene.World.GetUnresolvedComponents().AddField(scene.Entity, std::move(line));
    ASSERT_NO_FATAL_FAILURE(GetParam().Commit(scene, {11.0f, 5.0f}));
    scene.Reload({{"Health"}});
    ASSERT_EQ(scene.ArmorLine(), "@@");

    scene.Undo.Undo();
    EXPECT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{10.0f}));
    EXPECT_EQ(scene.ArmorLine(), "@@");
    scene.Undo.Redo();
    EXPECT_EQ(scene.ArmorLine(), "@@");
}

INSTANTIATE_TEST_SUITE_P(, StoredValueLineTest,
                         ::testing::Values(StepCase{"FieldEdit", &EditTheField},
                                           StepCase{"SeveralComponents", &EditSeveralComponents},
                                           StepCase{"Paste", &PasteTheComponent},
                                           StepCase{"WholeWorld", &RestoreTheWorld}),
                         [](const ::testing::TestParamInfo<StepCase>& info) { return std::string(info.param.Name); });

// The component or its entity goes before the reload, so the world has no line for Armor. The undo makes it.
TEST(StoredComponentLinesTest, AComponentThatComesBackAfterTheReloadBringsTheLineOfItsField)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    for (const bool isEntityDeleted : {false, true})
    {
        SCOPED_TRACE(isEntityDeleted ? "deleted entity" : "removed component");
        StepScene scene(isEntityDeleted ? "StoredLinesTest::Deleted" : "StoredLinesTest::Removed");
        if (isEntityDeleted)
            scene.Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
                "Delete", &scene.World, &scene.Notifications, std::vector<ECS::EntityHandle>{scene.Entity}));
        else
            Editor::CommitComponentRemoval(scene.World, &scene.Undo, &scene.Notifications, scene.Entity,
                                           scene.Stats.Id(), "Remove Stats");
        scene.Reload({{"Health"}});

        scene.Undo.Undo();
        EXPECT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{10.0f}));
        EXPECT_EQ(scene.ArmorLine(), "5");
    }
}

// Two components have one name in two namespaces. A reload takes a field of the second one and gives it back: the
// second gets its value, and nothing writes into the first or adds it.
TEST(StoredComponentLinesTest, AFieldThatComesBackGoesToItsOwnComponentOfTwoWithOneShortName)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    const RelayoutComponent::Fields whole{{"Health"}, {"Armor"}};
    for (const bool isFirstSaved : {true, false})
    {
        SCOPED_TRACE(isFirstSaved ? "a scene saves both" : "a scene saves the second one alone");
        const std::string shortName = isFirstSaved ? "SharedLine" : "SharedRuntimeLine";
        const RelayoutComponent first = RelayoutComponent::OfAModule("StoredLinesFirst::" + shortName, whole);
        if (!isFirstSaved)
            ECS::ComponentFieldRegistry::SetComponentDoNotSerialize(first.Id());
        StepScene scene("StoredLinesSecond::" + shortName);
        const ECS::EntityHandle withBoth = scene.World.CreateEntity();
        ASSERT_TRUE(first.Set(scene.World, withBoth, {1.0f, 2.0f}));
        ASSERT_TRUE(scene.Stats.Set(scene.World, withBoth, {30.0f, 40.0f}));

        scene.Reload({{"Health"}});
        EXPECT_EQ(scene.ArmorLine(), "5");
        scene.Reload(whole);
        EXPECT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{10.0f, 5.0f}));
        EXPECT_FALSE(scene.World.HasComponent(scene.Entity, first.Id()));
        EXPECT_EQ(scene.Stats.Get(scene.World, withBoth), (std::vector<float>{30.0f, 40.0f}));
        EXPECT_EQ(first.Get(scene.World, withBoth), (std::vector<float>{1.0f, 2.0f}));
        EXPECT_TRUE(scene.World.GetUnresolvedComponents().FieldsEmpty());
    }
}

// While the line of a field waits, a module brings a component of the same short name with a scene format of its own.
// The component of the line has its full name in a file then, and the field gets its value.
TEST(StoredComponentLinesTest, AWaitingLineGoesToItsComponentWhileAFormatOfAnotherOneHasItsShortName)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    const RelayoutComponent::Fields whole{{"Health"}, {"Armor"}};
    constexpr std::string_view kModule = "StoredLinesTest.LateFormat";
    StepScene scene("StoredLinesSecond::LateFormat");
    scene.Reload({{"Health"}});
    ASSERT_EQ(scene.ArmorLine(), "5");
    const RelayoutComponent other = RelayoutComponent::OfAModule("StoredLinesFirst::LateFormat", whole);
    {
        const ECS::ActiveRegistrationModuleScope module(kModule, 1);
        Scene::SceneSchemaRegistry::Register(
            std::make_unique<Scene::ReflectionSceneSchema>(other.Id(), "LateFormat"));
    }

    scene.Reload(whole);
    EXPECT_FALSE(scene.World.HasComponent(scene.Entity, other.Id()));
    EXPECT_EQ(scene.Stats.Get(scene.World, scene.Entity), (std::vector<float>{10.0f, 5.0f}));
    EXPECT_EQ(scene.ArmorLine(), "");
    Scene::SceneSchemaRegistry::PurgeModuleSchemas(kModule, 1);
}

// Two components of the game have the short name of kept lines. The lines apply to neither, and one error says so,
// however often an undo step asks. They apply when only one component has the name.
TEST(StoredComponentLinesTest, KeptLinesOfANameThatIsNotClearWaitUntilOneComponentHasIt)
{
    ASSERT_NO_FATAL_FAILURE(StartEngine());
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Error);
    const TestUtils::ScopedGameModule game;
    const RelayoutComponent first = game.AddComponent("StoredLinesFirst::UnclearLine");
    std::optional<TestUtils::ScopedGameModule> otherModule(std::in_place, "StoredLinesTest.Unclear");
    const RelayoutComponent second = otherModule->AddComponent("StoredLinesSecond::UnclearLine");
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.GetUnresolvedComponents().Add(entity, {"UnclearLine", {{"Value", "7"}}, {}});
    for (int step = 0; step < 2; ++step)
        EXPECT_EQ(Scene::ResolveKeptComponents(world), 0u);
    EXPECT_FALSE(world.HasComponent(entity, first.Id()));
    EXPECT_FALSE(world.HasComponent(entity, second.Id()));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(
                  log, "'StoredLinesFirst::UnclearLine' and 'StoredLinesSecond::UnclearLine'"),
              1u);

    otherModule.reset();
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u);
    EXPECT_EQ(first.Get(world, entity), std::vector<float>{7.0f});
}

// Two edits of Health, and then a reload brings Armor back with a value. The undo of each edit leaves Armor.
TEST(StoredComponentLossTest, AnUndoKeepsTheValueOfAFieldThatCameBackSinceTheEdit)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    RelayoutComponent stats("StoredLossTest::CameBack", {{"Health"}});
    const ECS::EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f}));
    auto edit = undo.BeginInteractiveEdit(
        "Set Stats",
        Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&world, {entity}, stats.Id(), &notifications));
    ASSERT_TRUE(stats.Set(world, entity, {11.0f}));
    edit.Commit();
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, entity, &undo, &notifications, "Set Stats",
                                                   [&] { return stats.Set(world, entity, {12.0f}); }));
    ASSERT_EQ(undo.GetUndoCount(), 2u);
    stats.Relayout(world, {{"Armor"}, {"Health"}});
    ASSERT_TRUE(stats.Set(world, entity, {7.0f, 12.0f}));

    undo.Undo();
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{7.0f, 11.0f})) << "the edit of several components";
    undo.Undo();
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{7.0f, 10.0f})) << "the field edit";
}

namespace
{
// The engine refused the last build of a module: its component has no handler, and the world holds its values.
class UnloadedModuleComponentTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        LoadModule(1);
        m_Entity = m_World.CreateEntity();
        ASSERT_TRUE(m_Stats->Set(m_World, m_Entity, {10.0f, 20.0f}));
        UnloadModule(1);
        ASSERT_EQ(ECS::ComponentRegistry::GetHandler(m_Stats->Id()), nullptr);
    }

    void TearDown() override { UnloadModule(2); }

    void LoadModule(std::uint64_t generation)
    {
        ECS::SetActiveRegistrationModule(kModule, generation);
        m_Stats.emplace(m_Name, RelayoutComponent::Fields{{"Health"}, {"Armor"}});
        ECS::ClearActiveRegistrationModule();
    }

    static void UnloadModule(std::uint64_t generation)
    {
        ECS::ComponentRegistry::PurgeModuleComponents(kModule, generation);
        ECS::ComponentFieldRegistry::PurgeModuleFieldTables(kModule, generation);
        ECS::ComponentFactory::PurgeModuleTypes(kModule, generation);
    }

    bool HasStats() const { return m_World.HasComponent(m_Entity, m_Stats->Id()); }

    // The values that the component has when its module loads again.
    std::vector<float> ValuesAfterTheModuleLoads()
    {
        LoadModule(2);
        return m_Stats->Get(m_World, m_Entity);
    }

    static constexpr const char* kModule = "UnloadedModuleTest";
    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    Editor::UndoRedoService m_Undo;
    std::string m_Name =
        std::string("UnloadedModuleTest::") + ::testing::UnitTest::GetInstance()->current_test_info()->name();
    std::optional<RelayoutComponent> m_Stats;
    ECS::EntityHandle m_Entity{};
};
} // namespace

TEST_F(UnloadedModuleComponentTest, ADeletedEntityComesBackWithIt)
{
    m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
        "Delete", &m_World, &m_Notifications, std::vector<ECS::EntityHandle>{m_Entity}));
    m_World.ProcessCommands();
    ASSERT_FALSE(m_World.IsValid(m_Entity));

    m_Undo.Undo();
    m_World.ProcessCommands();
    ASSERT_TRUE(m_World.IsValid(m_Entity));
    EXPECT_TRUE(HasStats());
    EXPECT_EQ(ValuesAfterTheModuleLoads(), (std::vector<float>{10.0f, 20.0f}));
}

TEST_F(UnloadedModuleComponentTest, RemoveComponentRemovesItAndAnUndoBringsItBack)
{
    Editor::CommitComponentRemoval(m_World, &m_Undo, &m_Notifications, m_Entity, m_Stats->Id(), "Remove Stats");
    EXPECT_FALSE(HasStats());

    m_Undo.Undo();
    EXPECT_TRUE(HasStats());
    EXPECT_EQ(ValuesAfterTheModuleLoads(), (std::vector<float>{10.0f, 20.0f}));
}

// One step removes it and adds a component of the engine. The undo takes back both.
TEST_F(UnloadedModuleComponentTest, AnEditOfSeveralComponentsUndoesAndRedoes)
{
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(m_World, m_Entity, &m_Undo, &m_Notifications, "Replace Stats", [&] {
        m_World.AddComponentImmediate(m_Entity, Components::Name{});
        return m_World.RemoveComponentByTypeIdImmediate(m_Entity, m_Stats->Id());
    }));

    m_Undo.Undo();
    EXPECT_FALSE(m_World.HasComponent<Components::Name>(m_Entity));
    EXPECT_TRUE(HasStats());
    m_Undo.Redo();
    EXPECT_TRUE(m_World.HasComponent<Components::Name>(m_Entity));
    EXPECT_FALSE(HasStats());
    m_Undo.Undo();
    EXPECT_EQ(ValuesAfterTheModuleLoads(), (std::vector<float>{10.0f, 20.0f}));
}

// The capture has no module, the restore has it. The component is in the capture, so the restore does not remove it.
TEST_F(UnloadedModuleComponentTest, ARestoreAfterTheModuleLoadsKeepsIt)
{
    const Editor::EntityComponentBytes captured = Editor::StepCapture(m_World).Entity(m_Entity);
    ASSERT_EQ(ValuesAfterTheModuleLoads(), (std::vector<float>{10.0f, 20.0f}));
    ASSERT_TRUE(m_Stats->Set(m_World, m_Entity, {11.0f, 21.0f}));

    ECS::StoredRestoreLog log;
    Editor::RestoreEntityComponents(m_World, m_Entity, captured, &m_Notifications, log);
    EXPECT_EQ(m_Stats->Get(m_World, m_Entity), (std::vector<float>{10.0f, 20.0f}));
}

// The Inspector section, its menu and the undo entry show this title.
TEST_F(UnloadedModuleComponentTest, ItKeepsItsTitle)
{
    const std::string unloaded = Editor::ComponentTitle(m_Stats->Id());
    LoadModule(2);
    EXPECT_EQ(unloaded, Editor::ComponentTitle(m_Stats->Id()));
}

INSTANTIATE_TEST_SUITE_P(
    , StoredComponentLayoutTest,
    ::testing::Values(LayoutCase{"SizeChange",
                                 {{"Health"}, {"Speed", 5.0f}, {"Armor"}},
                                 [](float health, float armor) { return std::vector<float>{health, 5.0f, armor}; }},
                      LayoutCase{"EqualSizeSwap",
                                 {{"Armor"}, {"Health"}},
                                 [](float health, float armor) { return std::vector<float>{armor, health}; }}),
    [](const ::testing::TestParamInfo<LayoutCase>& info) { return std::string(info.param.Name); });
