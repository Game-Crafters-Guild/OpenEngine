// CommitEntityComponentsEdit (UndoRedo/EntityComponentsEdit.h): a write that changes one
// component and adds another is one undo step; a refused or empty write records none.

#include "UndoRedo/EntityComponentsEdit.h"

#include "AssetCore/GUID.h"
#include "Components/Audio/AudioEmitter.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Rendering/AmbientLight.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "SharedEditorEngineTest.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoStepAt.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

Components::Name MakeName(const char* text)
{
    Components::Name name{};
    std::strncpy(name.value, text, sizeof(name.value) - 1);
    return name;
}

// A restore of kept lines reads the assets of the engine.
class KeptComponentsEditTest : public EditorTesting::SharedEditorEngineTest
{
};

} // namespace

// Undo puts back the changed component's bytes and removes the one the write added; redo
// brings both back. The step carries the caller's name.
TEST(EntityComponentsEditTest, AChangedAndAnAddedComponentAreOneStep)
{
    ECS::World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    const Mathematics::Vector3 unitScale(1.0f, 1.0f, 1.0f);
    world.AddComponentImmediate(
        entity, Components::Transform::FromTRS(Mathematics::WorldPosition{1.0, 2.0, 3.0}, Mathematics::Quaternion{}, unitScale));

    const bool applied = Editor::CommitEntityComponentsEdit(world, entity, &undo, &notifications, "Set Name", [&]() {
        world.GetComponentForWrite<Components::Transform>(entity)->Translate(3.0f, 3.0f, 3.0f);
        world.AddComponentImmediate(entity, MakeName("Tower"));
        return true;
    });
    ASSERT_TRUE(applied);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Set Name");

    undo.Undo();
    EXPECT_EQ(world.GetComponent<Components::Transform>(entity)->GetPosition().X, 1.0);
    EXPECT_FALSE(world.HasComponent<Components::Name>(entity));

    undo.Redo();
    EXPECT_EQ(world.GetComponent<Components::Transform>(entity)->GetPosition().X, 4.0);
    ASSERT_TRUE(world.HasComponent<Components::Name>(entity));
    EXPECT_EQ(world.GetComponent<Components::Name>(entity)->View(), "Tower");
}

// A refused write restores the starting state and records no step.
TEST(EntityComponentsEditTest, ARefusedEditRestoresItsStartingState)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, MakeName("Tower"));

    EXPECT_FALSE(Editor::CommitEntityComponentsEdit(world, entity, &undo, nullptr, "Set Name", []() { return false; }));
    EXPECT_TRUE(Editor::CommitEntityComponentsEdit(world, entity, &undo, nullptr, "Set Name", []() { return true; }));
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    EXPECT_FALSE(Editor::CommitEntityComponentsEdit(world, entity, &undo, nullptr, "Set Name", [&]() {
        world.AddComponentImmediate(entity, MakeName("Keep"));
        return false;
    }));
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(world.GetComponent<Components::Name>(entity)->View(), "Tower");
}

// A refused write gives back the lines of a component whose module is not loaded, and a write that changes only such
// lines is a step.
TEST_F(KeptComponentsEditTest, TheLinesOfAComponentThatIsNotLoadedArePartOfTheStep)
{
    constexpr const char* kComponent = "EditProbeNotLoaded";
    ECS::World world;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(entity, {kComponent, {{"Value", "5"}}, {}});
    const auto discard = [&](bool isAccepted)
    {
        return Editor::CommitEntityComponentsEdit(world, entity, &undo, nullptr, "Revert", [&]()
                                                  { return store.DiscardComponent(entity, kComponent) && isAccepted; });
    };

    EXPECT_FALSE(discard(false));
    EXPECT_TRUE(store.Map().contains(entity));
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    EXPECT_TRUE(discard(true));
    EXPECT_FALSE(store.Map().contains(entity));
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    ASSERT_TRUE(store.Map().contains(entity));
    EXPECT_EQ(store.Map().at(entity).front().Props,
              (std::vector<std::pair<std::string, std::string>>{{"Value", "5"}}));
}

// An entity keeps two components of one name when an entity id in them names two entities. An undo and a redo of a step
// that changes the second one leave the first one as it is.
TEST_F(KeptComponentsEditTest, AStepOnTheSecondOfTwoKeptComponentsOfOneNameLeavesTheFirst)
{
    constexpr const char* kComponent = "EditProbeKeptTwice";
    ECS::World world;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(entity, {kComponent, {{"Target", "door"}, {"Fuel", "4"}}, {{"door", world.CreateEntity()}}});
    store.Add(entity, {kComponent, {{"Target", "door"}, {"Value", "5"}}, {{"door", world.CreateEntity()}}});
    const std::vector<ECS::PreservedComponent> before = store.Map().at(entity);
    ASSERT_EQ(before.size(), 2u);

    const auto isUndone = [&](const auto& change)
    {
        const auto edit = [&]()
        {
            change(store.Map().at(entity));
            return true;
        };
        EXPECT_TRUE(Editor::CommitEntityComponentsEdit(world, entity, &undo, nullptr, "Revert", edit));
        const std::vector<ECS::PreservedComponent> after = store.Map().at(entity);
        EXPECT_NE(after, before);
        undo.Undo();
        EXPECT_EQ(store.Map().at(entity), before);
        undo.Redo();
        EXPECT_EQ(store.Map().at(entity), after);
        undo.Undo();
        return store.Map().at(entity) == before;
    };
    EXPECT_TRUE(isUndone([](auto& kept) { kept.pop_back(); }));
    EXPECT_TRUE(isUndone([](auto& kept) { kept.back().Props.back().second = "6"; }));
    EXPECT_TRUE(isUndone([](auto& kept) { kept.back().Props.pop_back(); }));
}

// A step whose entity is destroyed outside the history is passed over: undo moves past it with no
// error, and the next undo still reaches the step before it.
TEST(EntityComponentsEditTest, AStepWhoseEntityIsGoneIsPassedOver)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle kept = world.CreateEntity();
    const ECS::EntityHandle gone = world.CreateEntity();
    world.AddComponentImmediate(kept, MakeName("Kept"));
    world.AddComponentImmediate(gone, MakeName("Gone"));
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, kept, &undo, nullptr, "Set Name", [&]() {
        world.AddComponentImmediate(kept, MakeName("Kept Renamed"));
        return true;
    }));
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, gone, &undo, nullptr, "Set Name", [&]() {
        world.AddComponentImmediate(gone, MakeName("Gone Renamed"));
        return true;
    }));
    world.DestroyEntityImmediate(gone);

    undo.Undo();
    EXPECT_TRUE(undo.GetLastError().empty()) << undo.GetLastError();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(world.GetComponent<Components::Name>(kept)->View(), "Kept");
}

// A save writes the reference to the baked data into the surface with no undo step. An undo and a redo of an edit from
// before the save change the edited value only.
TEST(EntityComponentsEditTest, AnUndoKeepsTheBakedDataThatASaveGaveTheSurface)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::NavigationSurface{});
    const auto surface = [&world, entity] { return *world.GetComponent<Components::NavigationSurface>(entity); };
    const float32 radius = surface().AgentRadius;
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, entity, &undo, nullptr, "Agent Radius", [&]() {
        world.GetComponentForWrite<Components::NavigationSurface>(entity)->AgentRadius = radius + 1.0f;
        return true;
    }));
    const GUID bakedData = GUID::Generate();
    world.GetComponentForWrite<Components::NavigationSurface>(entity)->BakedData.Set(bakedData);

    undo.Undo();
    EXPECT_EQ(surface().AgentRadius, radius);
    EXPECT_EQ(surface().BakedData.ToGuid(), bakedData);
    undo.Redo();
    EXPECT_EQ(surface().AgentRadius, radius + 1.0f);
    EXPECT_EQ(surface().BakedData.ToGuid(), bakedData);
}

// The enable state a write switches (the component's ComponentDisabled tag) is part of the step:
// undo and redo switch it back and forth.
TEST(EntityComponentsEditTest, ASwitchedEnableStateIsPartOfTheStep)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::AudioEmitter{});
    const ECS::ComponentTypeId emitterType = ECS::GetComponentTypeId<Components::AudioEmitter>();

    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, entity, &undo, nullptr, "Set AudioEmitter", [&]() {
        return world.SetComponentEnabledImmediate(entity, emitterType, false);
    }));
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FALSE(world.IsComponentEnabled(entity, emitterType));
    undo.Undo();
    EXPECT_TRUE(world.IsComponentEnabled(entity, emitterType));
    undo.Redo();
    EXPECT_FALSE(world.IsComponentEnabled(entity, emitterType));
}

// Flipping only compiler padding bytes in a reflected component adds no undo step and sends no notification.
TEST(EntityComponentsEditTest, APaddingOnlyWriteRecordsNoStep)
{
    constexpr std::size_t kTailStart =
        offsetof(Components::AmbientLight, AffectSpecular) + sizeof(Components::AmbientLight::AffectSpecular);
    ASSERT_LT(kTailStart, sizeof(Components::AmbientLight));

    ECS::World world;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::AmbientLight{});
    constexpr ECS::ComponentTypeId kTypeId = ECS::GetComponentTypeId<Components::AmbientLight>();

    constexpr std::uint8_t kPaddingFlipMask = 0xA5u;
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(entity, kTypeId, bytes));
    ASSERT_EQ(bytes.size(), sizeof(Components::AmbientLight));
    for (std::size_t offset = kTailStart; offset < bytes.size(); ++offset)
        bytes[offset] ^= kPaddingFlipMask;

    int notifyCount = 0;
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(
        world, entity, &undo, nullptr, "Set AmbientLight",
        [&world, entity, &bytes]() {
            return world.SetComponentBytesImmediate(entity, kTypeId, bytes.data(), bytes.size());
        },
        [&notifyCount]() { ++notifyCount; }));
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(notifyCount, 0);

    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(
        world, entity, &undo, nullptr, "Set AmbientLight",
        [&world, entity]() {
            world.GetComponentForWrite<Components::AmbientLight>(entity)->AffectSpecular = true;
            return true;
        },
        [&notifyCount]() { ++notifyCount; }));
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_EQ(notifyCount, 1);
}

// A blob component with a partial field table compares whole bytes, so edits outside listed fields record a step.
TEST(EntityComponentsEditTest, ABlobComponentChangeOutsideReflectedFieldsRecordsAStep)
{
    struct ScriptBlobProbe
    {
        float PublicValue = 1.0f;
        std::int32_t PrivateBacking = 10;
    };
    struct ScopedBlobCleanup
    {
        ECS::ComponentTypeId TypeId = 0;
        ~ScopedBlobCleanup()
        {
            ECS::ComponentFieldRegistry::UnregisterForTests(TypeId);
            ECS::ComponentRegistry::UnregisterComponentForTests(TypeId);
        }
    };

    constexpr const char* kBlobName = "Probe.EntityEditScriptBlob";
    const ECS::ComponentTypeId blobType = ECS::ComponentRegistry::RegisterBlobComponent(kBlobName, sizeof(ScriptBlobProbe));
    ASSERT_NE(blobType, 0u);
    const ScopedBlobCleanup cleanup{blobType};
    const ECS::FieldInfo partialFields[] = {
        ECS::FieldInfo{"PublicValue", static_cast<std::uint32_t>(offsetof(ScriptBlobProbe, PublicValue)),
                       sizeof(ScriptBlobProbe::PublicValue), ECS::FieldTypeId::Float},
    };
    ECS::ComponentFieldRegistry::RegisterOwned(blobType, partialFields, kBlobName);

    ECS::World world;
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.CreateEntity();
    const ScriptBlobProbe initial{};
    ASSERT_TRUE(world.SetComponentBytesImmediate(entity, blobType, &initial, sizeof(initial)));

    ScriptBlobProbe updated = initial;
    updated.PrivateBacking = 99;
    int notifyCount = 0;
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(
        world, entity, &undo, nullptr, "Set ScriptBlobProbe",
        [&world, entity, blobType, &updated]() {
            return world.SetComponentBytesImmediate(entity, blobType, &updated, sizeof(updated));
        },
        [&notifyCount]() { ++notifyCount; }));
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_EQ(notifyCount, 1);

    undo.Undo();
    std::vector<std::uint8_t> restoredBytes;
    ASSERT_TRUE(world.CaptureComponentBytes(entity, blobType, restoredBytes));
    ScriptBlobProbe restored{};
    ASSERT_EQ(restoredBytes.size(), sizeof(restored));
    std::memcpy(&restored, restoredBytes.data(), sizeof(restored));
    EXPECT_EQ(restored.PrivateBacking, 10);
}
