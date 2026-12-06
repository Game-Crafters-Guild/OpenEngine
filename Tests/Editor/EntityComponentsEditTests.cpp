// CommitEntityComponentsEdit (UndoRedo/EntityComponentsEdit.h): a write that changes one
// component and adds another is one undo step; a refused or empty write records none.

#include "UndoRedo/EntityComponentsEdit.h"

#include "Components/Audio/AudioEmitter.h"
#include "Components/Name.h"
#include "Components/Rendering/AmbientLight.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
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
    EXPECT_STREQ(undo.GetUndoNameAt(undo.GetUndoCount() - 1), "Set Name");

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
