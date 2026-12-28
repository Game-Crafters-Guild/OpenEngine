// A paste, a reset, restored settings and an undo write whole components. What the running editor keeps in a component,
// for example its body in the physics world, must stay with the object (TakeRuntimeState).

#include "Scene/RuntimeState.h"

#include "AI/RecordStore.h"
#include "AIECS/AiGroupKnowledge.h"
#include "AIECS/Components/AiGroup.h"
#include "Components/Animation/Animator.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Terrain/Terrain.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Inspectors/ComponentClipboard/ComponentClipboardText.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"
#include "Inspectors/SavedComponentSettings/ComponentSettings.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ScopedTestPhysics.h"
#include "SharedEditorEngineTest.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
using Components::AiGroup;
using Components::Animator;
using Components::CharacterController;
using Components::NavigationAgentState;
using Components::NavigationSurface;
using Components::PhysicsBody;

// A reset and restored settings need the components that the engine registers.
class EntityRuntimeStateTests : public EditorTesting::SharedEditorEngineTest
{
  protected:
    static constexpr float32 kStep = 1.0f / 60.0f;

    void MakeBodies() { m_InitBodies.Update(m_World, kStep); }
    void MakeCharacters() { m_InitCharacters.Update(m_World, kStep); }

    static Physics::PhysicsWorld& World() { return *PhysicsECS::PhysicsWorldService::TryGet(); }

    ECS::EntityHandle MakeSphere(float32 x)
    {
        return m_Physics.CreateDynamicSphere(m_World, Mathematics::WorldPosition(x, 5.0, 0.0));
    }

    ECS::EntityHandle MakeCharacter(float32 x)
    {
        const ECS::EntityHandle entity = Make(Components::Transform::FromTRS(
            Mathematics::WorldPosition(x, 2.0, 0.0), Mathematics::Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
            Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
        m_World.AddComponentImmediate(entity, Components::WorldTransform{});
        m_World.AddComponentImmediate(entity, CharacterController{});
        return entity;
    }

    // The body of `entity` when the physics world has it.
    bool HasLiveBody(ECS::EntityHandle entity) const
    {
        const auto* body = m_World.GetComponent<PhysicsBody>(entity);
        return body && body->initialized && World().IsBodyValid(body->body);
    }

    template <typename T>
    ECS::EntityHandle Make(const T& component)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, component);
        return entity;
    }

    // Copy and paste of the component `T`, as the Inspector does it.
    template <typename T>
    void Paste(ECS::EntityHandle copied, ECS::EntityHandle target)
    {
        const std::optional<Editor::CopiedComponent> copy =
            Editor::CopyComponent(m_World, copied, ECS::GetComponentTypeId<T>());
        ASSERT_TRUE(copy);
        const Editor::ComponentClipboardPaste paste =
            Editor::ResolveComponentPaste(Editor::EncodeComponentClipboard({&*copy, 1}));
        ASSERT_TRUE(Editor::CommitComponentPaste(m_World, &m_Undo, nullptr, target, "Paste", paste.Components, nullptr,
                                                 nullptr)
                        .Pasted);
    }

    // The Inspector gives a reset the values that it showed first: here those of the time before Play, without a body.
    void ResetBody(ECS::EntityHandle entity)
    {
        PhysicsBody shownFirst{};
        shownFirst.motionType = Physics::MotionType::Dynamic;
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&shownFirst);
        std::string error;
        ASSERT_TRUE(Editor::ResetComponentValues(m_World, entity, ECS::GetComponentTypeId<PhysicsBody>(),
                                                 {bytes, bytes + sizeof(PhysicsBody)}, nullptr, &m_Undo, nullptr,
                                                 error))
            << error;
    }

    ScopedTestPhysics m_Physics;
    ECS::World m_World;
    Editor::UndoRedoService m_Undo;
    PhysicsECS::PhysicsInitSystem m_InitBodies;
    PhysicsECS::CharacterControllerSystem m_InitCharacters;
};
} // namespace

TEST_F(EntityRuntimeStateTests, APasteOntoABodyLeavesEachObjectItsOwnBody)
{
    const ECS::EntityHandle copied = MakeSphere(0.0f);
    m_World.GetComponentForWrite<PhysicsBody>(copied)->mass = 3.0f;
    const ECS::EntityHandle target = MakeSphere(9.0f);
    ASSERT_EQ(World().GetBodyCount(), 2u);
    const Physics::BodyHandle own = m_World.GetComponent<PhysicsBody>(target)->body;

    ASSERT_NO_FATAL_FAILURE(Paste<PhysicsBody>(copied, target));
    MakeBodies();
    EXPECT_TRUE(HasLiveBody(copied) && HasLiveBody(target));
    EXPECT_NE(m_World.GetComponent<PhysicsBody>(target)->body.Value(),
              m_World.GetComponent<PhysicsBody>(copied)->body.Value())
        << "both objects have one body";
    EXPECT_FLOAT_EQ(m_World.GetComponent<PhysicsBody>(target)->mass, 3.0f);
    EXPECT_FALSE(World().IsBodyValid(own)) << "the body in the world has the values of before the paste";
    EXPECT_EQ(World().GetBodyCount(), 2u) << "a body has no object";

    m_Undo.Undo();
    MakeBodies();
    EXPECT_TRUE(HasLiveBody(target));
    EXPECT_FLOAT_EQ(m_World.GetComponent<PhysicsBody>(target)->mass, 1.0f);
    EXPECT_EQ(World().GetBodyCount(), 2u) << "the undo left a body without an object";
}

TEST_F(EntityRuntimeStateTests, AResetAndItsUndoLeaveNoBodyWithoutAnObject)
{
    const ECS::EntityHandle entity = MakeSphere(0.0f);
    m_World.GetComponentForWrite<PhysicsBody>(entity)->mass = 3.0f;
    ASSERT_EQ(World().GetBodyCount(), 1u);

    ASSERT_NO_FATAL_FAILURE(ResetBody(entity));
    MakeBodies();
    EXPECT_TRUE(HasLiveBody(entity));
    EXPECT_EQ(World().GetBodyCount(), 1u) << "the reset left a body without an object";

    m_Undo.Undo();
    MakeBodies();
    EXPECT_TRUE(HasLiveBody(entity));
    EXPECT_FLOAT_EQ(m_World.GetComponent<PhysicsBody>(entity)->mass, 3.0f);
    EXPECT_EQ(World().GetBodyCount(), 1u) << "the undo left a body without an object";
}

// The step has the component of a time before Play, when it had no body.
TEST_F(EntityRuntimeStateTests, AnUndoOfAFieldEditBuildsTheBodyAgainFromTheOldValue)
{
    const ECS::EntityHandle entity = MakeSphere(0.0f);
    {
        Editor::UndoRedoService::InteractiveEdit edit = m_Undo.BeginInteractiveEdit(
            "Edit Mass", Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
                             &m_World, {entity}, ECS::GetComponentTypeId<PhysicsBody>(), nullptr));
        ASSERT_TRUE(edit);
        auto* body = m_World.GetComponentForWrite<PhysicsBody>(entity);
        body->mass = 3.0f;
        body->initialized = false;
        edit.Commit();
    }
    MakeBodies();
    ASSERT_TRUE(HasLiveBody(entity));

    m_Undo.Undo();
    MakeBodies();
    EXPECT_TRUE(HasLiveBody(entity)) << "the undo names the body of the time before the edit";
    EXPECT_FLOAT_EQ(m_World.GetComponent<PhysicsBody>(entity)->mass, 1.0f);
    EXPECT_EQ(World().GetBodyCount(), 1u) << "the undo left a body without an object";
}

TEST_F(EntityRuntimeStateTests, RestoredSettingsLeaveNoBodyWithoutAnObject)
{
    const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<PhysicsBody>();
    const ECS::EntityHandle entity = MakeSphere(0.0f);
    const Editor::ComponentSettings settings{"Light", {"PhysicsBody.mass = 0.5"}};
    std::string error;
    ASSERT_TRUE(
        Editor::RestoreComponentSettings(m_World, entity, typeId, settings, nullptr, &m_Undo, nullptr, error))
        << error;
    MakeBodies();
    EXPECT_TRUE(HasLiveBody(entity));
    EXPECT_FLOAT_EQ(m_World.GetComponent<PhysicsBody>(entity)->mass, 0.5f);
    EXPECT_EQ(World().GetBodyCount(), 1u) << "the restore left a body without an object";
}

// A revert to the prefab and a revert to the version control baseline write a line of a scene file.
TEST_F(EntityRuntimeStateTests, ALineOfASceneFileLeavesNoBodyWithoutAnObject)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("PhysicsBody");
    ASSERT_NE(schema, nullptr);
    const ECS::EntityHandle entity = MakeSphere(0.0f);
    const auto writeMass = [&]
    {
        std::string error;
        EXPECT_TRUE(Editor::CommitEntityComponentsEdit(
            m_World, entity, &m_Undo, nullptr, "Revert",
            [&] { return schema->ApplyProperty(m_World, entity, {}, "mass", "3", &error); }))
            << error;
    };

    writeMass();
    MakeBodies();
    EXPECT_TRUE(HasLiveBody(entity));
    EXPECT_FLOAT_EQ(m_World.GetComponent<PhysicsBody>(entity)->mass, 3.0f);
    EXPECT_EQ(World().GetBodyCount(), 1u) << "the line left a body without an object";

    // No step runs between the line and its undo.
    m_Undo.Undo();
    writeMass();
    m_Undo.Undo();
    MakeBodies();
    EXPECT_TRUE(HasLiveBody(entity));
    EXPECT_FLOAT_EQ(m_World.GetComponent<PhysicsBody>(entity)->mass, 1.0f);
    EXPECT_EQ(World().GetBodyCount(), 1u) << "the undo left a body without an object";
}

TEST_F(EntityRuntimeStateTests, APasteOntoACharacterLeavesEachObjectItsOwnCharacter)
{
    const ECS::EntityHandle copied = MakeCharacter(0.0f);
    const ECS::EntityHandle target = MakeCharacter(9.0f);
    MakeCharacters();
    const Physics::CharacterHandle own = m_World.GetComponent<CharacterController>(target)->character;
    ASSERT_TRUE(World().IsCharacterValid(own));

    ASSERT_NO_FATAL_FAILURE(Paste<CharacterController>(copied, target));
    MakeCharacters();
    const Physics::CharacterHandle ofCopied = m_World.GetComponent<CharacterController>(copied)->character;
    const Physics::CharacterHandle after = m_World.GetComponent<CharacterController>(target)->character;
    EXPECT_NE(after.Value(), ofCopied.Value()) << "both objects have one character";
    EXPECT_TRUE(World().IsCharacterValid(after) && World().IsCharacterValid(ofCopied));
    EXPECT_FALSE(World().IsCharacterValid(own)) << "the character of before has no object";
}

// In a paused Play no step comes between an edit and a delete, so the body and the character wait for their rebuild.
TEST_F(EntityRuntimeStateTests, ADeleteAfterAnEditLeavesNoBodyAndNoCharacterWithoutAnObject)
{
    const ECS::EntityHandle ball = MakeSphere(0.0f);
    const ECS::EntityHandle walker = MakeCharacter(9.0f);
    MakeCharacters();
    auto* body = m_World.GetComponentForWrite<PhysicsBody>(ball);
    const Physics::BodyHandle ownBody = body->body;
    body->initialized = false;
    auto* controller = m_World.GetComponentForWrite<CharacterController>(walker);
    const Physics::CharacterHandle ownCharacter = controller->character;
    controller->initialized = false;
    ASSERT_TRUE(World().IsBodyValid(ownBody) && World().IsCharacterValid(ownCharacter));

    Editor::DeleteEntitiesCommand command("Delete", &m_World, nullptr, {ball, walker});
    command.Do();
    EXPECT_FALSE(World().IsBodyValid(ownBody)) << "the body has no object";
    EXPECT_FALSE(World().IsCharacterValid(ownCharacter)) << "the character has no object";

    command.Undo();
    MakeBodies();
    MakeCharacters();
    EXPECT_TRUE(HasLiveBody(ball));
    EXPECT_TRUE(World().IsCharacterValid(m_World.GetComponent<CharacterController>(walker)->character));
}

// The remove hook of a delete gives back the place of a walker in its crowd, its path and its stamped cells. With the
// old numbers the walker would never join the crowd again, or two walkers would steer one agent of it.
TEST_F(EntityRuntimeStateTests, AnUndoOfADeleteGivesAWalkerItsOrderAndNoPlaceInTheCrowd)
{
    NavigationAgentState walking;
    walking.Destination = Mathematics::WorldPosition(7.0, 0.0, 0.0);
    walking.HasDestination = true;
    walking.PathDirty = false;
    walking.Order = 4;
    walking.PathIndex = 2;
    walking.PathGeneration = 3;
    walking.CellReservationOwner = 5;
    walking.CrowdAgentHandle = 1;
    walking.CrowdGeneration = 6;
    const ECS::EntityHandle walker = Make(walking);

    Editor::DeleteEntitiesCommand command("Delete", &m_World, nullptr, {walker});
    command.Do();
    ASSERT_FALSE(m_World.IsValid(walker));
    command.Undo();
    const auto* revived = m_World.GetComponent<NavigationAgentState>(walker);
    ASSERT_NE(revived, nullptr);
    EXPECT_EQ(revived->CrowdAgentHandle, -1);
    EXPECT_EQ(revived->CellReservationOwner, 0u);
    EXPECT_EQ(revived->PathGeneration, 0u);
    EXPECT_TRUE(revived->HasDestination && revived->PathDirty) << "the walker asks for no path";
    EXPECT_EQ(revived->Order, 4u);
    EXPECT_EQ(revived->Destination, walking.Destination);
}

// Extraction builds a new tile set when the settings of a terrain change. The step has the handle of the set before,
// and only the terrain that names a set frees it.
TEST_F(EntityRuntimeStateTests, AnUndoOfATerrainEditKeepsTheTileSetThatTheTerrainHasNow)
{
    Components::Terrain terrain{};
    terrain.PlanetRadius = 2000.0f;
    terrain.TiledTerrainHandle = 3;
    terrain.TiledTerrainGeneration = 1;
    const ECS::EntityHandle entity = Make(terrain);
    {
        Editor::UndoRedoService::InteractiveEdit edit = m_Undo.BeginInteractiveEdit(
            "Edit Radius", Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
                               &m_World, {entity}, ECS::GetComponentTypeId<Components::Terrain>(), nullptr));
        ASSERT_TRUE(edit);
        m_World.GetComponentForWrite<Components::Terrain>(entity)->PlanetRadius = 3000.0f;
        edit.Commit();
    }
    m_World.GetComponentForWrite<Components::Terrain>(entity)->TiledTerrainHandle = 4;

    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<Components::Terrain>(entity)->PlanetRadius, 2000.0f);
    EXPECT_EQ(m_World.GetComponent<Components::Terrain>(entity)->TiledTerrainHandle, 4u)
        << "no terrain names the new set, so nothing frees it";
    m_Undo.Redo();
    EXPECT_EQ(m_World.GetComponent<Components::Terrain>(entity)->PlanetRadius, 3000.0f);
    EXPECT_EQ(m_World.GetComponent<Components::Terrain>(entity)->TiledTerrainHandle, 4u);
}

// The step has the group of a time before its first record.
TEST_F(EntityRuntimeStateTests, AnUndoAndAPasteKeepTheRecordsOfAnAiGroup)
{
    AIECS::RegisterAiWorldHooks(m_World);
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("AiGroup");
    ASSERT_NE(schema, nullptr);
    const ECS::EntityHandle entity = Make(AiGroup{});
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(m_World, entity, &m_Undo, nullptr, "Forget Ticks", [&] {
        m_World.GetComponentForWrite<AiGroup>(entity)->ForgetTicks = 7;
        return true;
    }));
    std::string error;
    ASSERT_TRUE(schema->ApplyProperty(m_World, entity, {}, "records", "[(5, 0, 1, (1, 2, 3), 1, 0, 0, 5, 6)]", &error))
        << error;

    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<AiGroup>(entity)->ForgetTicks, AiGroup{}.ForgetTicks);
    const AI::RecordStore* records = AIECS::FindGroupRecords(m_World, entity);
    ASSERT_NE(records, nullptr) << "the undo took the records away";
    EXPECT_EQ(records->GetCount(), 1u);

    AiGroup other;
    other.ForgetTicks = 9;
    ASSERT_NO_FATAL_FAILURE(Paste<AiGroup>(Make(other), entity));
    EXPECT_EQ(m_World.GetComponent<AiGroup>(entity)->ForgetTicks, 9u);
    EXPECT_EQ(AIECS::FindGroupRecords(m_World, entity), records) << "the paste took the records away";
}

// The player of an animation graph and the map of a navigation surface are freed with the object that has them.
TEST_F(EntityRuntimeStateTests, APasteKeepsThePlayerAndTheMapOfTheObject)
{
    Animator player;
    player.speedScale = 2.0f;
    player.graphRuntimeId = 7;
    player.eventCollectorId = 8;
    Animator ownPlayer;
    ownPlayer.graphRuntimeId = 9;
    ownPlayer.eventCollectorId = 10;
    const ECS::EntityHandle animated = Make(ownPlayer);
    ASSERT_NO_FATAL_FAILURE(Paste<Animator>(Make(player), animated));
    EXPECT_EQ(m_World.GetComponent<Animator>(animated)->graphRuntimeId, 9u);
    EXPECT_EQ(m_World.GetComponent<Animator>(animated)->eventCollectorId, 10u);
    EXPECT_FLOAT_EQ(m_World.GetComponent<Animator>(animated)->speedScale, 2.0f);

    NavigationSurface surface;
    surface.CellSize = 0.25f;
    surface.NavMapIndex = 3;
    surface.NavMapGeneration = 4;
    surface.BakeVersion = 5;
    NavigationSurface ownSurface;
    ownSurface.NavMapIndex = 6;
    ownSurface.NavMapGeneration = 7;
    ownSurface.BakeVersion = 8;
    const ECS::EntityHandle walkable = Make(ownSurface);
    const ECS::EntityHandle copied = Make(surface);
    ASSERT_NO_FATAL_FAILURE(Paste<NavigationSurface>(copied, walkable));
    EXPECT_EQ(m_World.GetComponent<NavigationSurface>(walkable)->NavMapIndex, 6u);
    EXPECT_EQ(m_World.GetComponent<NavigationSurface>(walkable)->NavMapGeneration, 7u);
    EXPECT_EQ(m_World.GetComponent<NavigationSurface>(walkable)->BakeVersion, 8u);
    EXPECT_FLOAT_EQ(m_World.GetComponent<NavigationSurface>(walkable)->CellSize, 0.25f);

    const ECS::EntityHandle added = m_World.CreateEntity();
    ASSERT_NO_FATAL_FAILURE(Paste<NavigationSurface>(copied, added));
    EXPECT_EQ(m_World.GetComponent<NavigationSurface>(added)->NavMapIndex, 0u) << "two objects name one map";
}
