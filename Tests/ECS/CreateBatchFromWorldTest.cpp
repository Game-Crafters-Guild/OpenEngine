// World::CreateBatchFromWorld: the cross-world batch clone the prefab library spawns through.
// World::ClearEntityReferences: the clear of the fields that name the members a placement removes.
// World::RedirectEntityReferences: the fields of a copy inside one world name the copies.

#include <gtest/gtest.h>

#include "ECS/ClonePlan.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/EntityRemap.h"
#include "ECS/Reflection.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "TestComponents.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine::ECS;
using namespace GameEngine::ECS::test;

// Entity fields in an array of structs, which is in an array of structs.
struct CloneSeat
{
    float Height = 0.0f;
    EntityHandle Rider{};
};
GE_REFLECT(CloneSeat, Height, Rider);

struct CloneBench
{
    EntityHandle Owner{};
    CloneSeat Seats[2];
};
GE_REFLECT(CloneBench, Owner, Seats);

struct CloneCarriage
{
    CloneBench Benches[2];
};
GE_REFLECT(CloneCarriage, Benches);

namespace
{
// The world's parent relation; not reflected, so the clone finds it through the relation.
struct CloneParentLink
{
    uint32 Depth = 0;
    EntityHandle Parent{};
};

// A parent relation that is also a reflected entity field, as the scene's parent link is.
struct ReflectedParentLink
{
    EntityHandle Parent{};
};

// Reflected entity fields: one handle and an array of two.
struct CloneTargets
{
    float Weight = 0.0f;
    EntityHandle Target{};
    EntityHandle Others[2]{};
};

constexpr std::size_t kTemplateSize = 20;

void RegisterCloneComponents(World& world)
{
    AutoComponentRegistrar<CloneParentLink>::EnsureRegistered();
    AutoComponentRegistrar<CloneTargets>::EnsureRegistered();
    world.SetParentRelation(GetComponentTypeId<CloneParentLink>(),
                            static_cast<uint32>(offsetof(CloneParentLink, Parent)));
    static const std::array<FieldInfo, 3> kFields = {
        FieldInfo{"Weight", static_cast<std::uint32_t>(offsetof(CloneTargets, Weight)), sizeof(float),
                  FieldTypeId::Float},
        FieldInfo{"Target", static_cast<std::uint32_t>(offsetof(CloneTargets, Target)), sizeof(EntityHandle),
                  FieldTypeId::EntityHandle},
        FieldInfo{"Others", static_cast<std::uint32_t>(offsetof(CloneTargets, Others)), 2 * sizeof(EntityHandle),
                  FieldTypeId::EntityHandle},
    };
    ComponentFieldRegistry::Register(GetComponentTypeId<CloneTargets>(), kFields, "CloneTargets");
}

// A 20-entity tree in three archetypes: a root, then children under the root or the
// previous child. Every fifth child names the root, its previous sibling and `outside`,
// an entity outside the tree.
std::vector<EntityHandle> BuildTemplate(World& world, EntityHandle outside)
{
    std::vector<EntityHandle> entities;
    const EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Position{1.0f, 2.0f, 3.0f});
    entities.push_back(root);
    for (std::size_t i = 1; i < kTemplateSize; ++i)
    {
        const EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Position{static_cast<float32>(i), 0.5f, -static_cast<float32>(i)});
        const EntityHandle parent = (i % 3 == 0) ? entities[i - 1] : root;
        world.AddComponentImmediate(entity, CloneParentLink{static_cast<uint32>(i), parent});
        if (i % 2 == 0)
            world.AddComponentImmediate(entity, Velocity{static_cast<float32>(i) * 2.0f, 0.0f, 1.0f});
        if (i % 5 == 0)
        {
            CloneTargets targets;
            targets.Weight = static_cast<float>(i) * 0.25f;
            targets.Target = root;
            targets.Others[0] = entities[i - 1];
            targets.Others[1] = outside;
            world.AddComponentImmediate(entity, targets);
        }
        entities.push_back(entity);
    }
    return entities;
}

std::size_t IndexOf(std::span<const EntityHandle> entities, EntityHandle entity)
{
    return static_cast<std::size_t>(std::find(entities.begin(), entities.end(), entity) - entities.begin());
}

std::size_t CountOf(std::span<const EntityHandle> entities, EntityHandle entity)
{
    return static_cast<std::size_t>(std::count(entities.begin(), entities.end(), entity));
}

// Every component of targets[i] equals sources[i]'s, its entity fields re-pointed into `targets`.
void ExpectCopyOf(const World& source, std::span<const EntityHandle> sources, const World& target,
                  std::span<const EntityHandle> targets)
{
    for (std::size_t i = 0; i < sources.size(); ++i)
    {
        const Position* sourcePosition = source.GetComponent<Position>(sources[i]);
        const Position* targetPosition = target.GetComponent<Position>(targets[i]);
        ASSERT_NE(targetPosition, nullptr) << "entity " << i;
        EXPECT_EQ(targetPosition->x, sourcePosition->x);
        EXPECT_EQ(targetPosition->y, sourcePosition->y);
        EXPECT_EQ(targetPosition->z, sourcePosition->z);
        EXPECT_EQ(target.HasComponent<Velocity>(targets[i]), source.HasComponent<Velocity>(sources[i]));
        if (const Velocity* velocity = source.GetComponent<Velocity>(sources[i]))
        {
            EXPECT_EQ(target.GetComponent<Velocity>(targets[i])->x, velocity->x);
        }

        if (const CloneParentLink* link = source.GetComponent<CloneParentLink>(sources[i]))
        {
            const CloneParentLink* cloned = target.GetComponent<CloneParentLink>(targets[i]);
            ASSERT_NE(cloned, nullptr);
            EXPECT_EQ(cloned->Depth, link->Depth);
            EXPECT_EQ(cloned->Parent, targets[IndexOf(sources, link->Parent)]) << "entity " << i;
        }
        if (const CloneTargets* fields = source.GetComponent<CloneTargets>(sources[i]))
        {
            const CloneTargets* cloned = target.GetComponent<CloneTargets>(targets[i]);
            ASSERT_NE(cloned, nullptr);
            EXPECT_EQ(cloned->Weight, fields->Weight);
            EXPECT_EQ(cloned->Target, targets[IndexOf(sources, fields->Target)]);
            EXPECT_EQ(cloned->Others[0], targets[IndexOf(sources, fields->Others[0])]);
            EXPECT_FALSE(target.IsValid(cloned->Others[1])) << "a handle outside the span becomes invalid";
        }
    }
}
// `actual` holds a T exactly when `expected` does, with the same bytes.
template <typename T>
void ExpectSameBytes(const World& expectedWorld, EntityHandle expected, const World& actualWorld, EntityHandle actual,
                     std::size_t entry)
{
    const T* want = expectedWorld.GetComponent<T>(expected);
    const T* got = actualWorld.GetComponent<T>(actual);
    ASSERT_EQ(got != nullptr, want != nullptr) << "entry " << entry;
    if (want)
    {
        EXPECT_EQ(std::memcmp(got, want, sizeof(T)), 0) << "entry " << entry;
    }
}

// Builds `plan` again from `sources` of `source` with its first allocation denied, then its second, and so on
// until a build succeeds: each plan that is not complete is refused, whatever the plan held before.
void ExpectAnIncompletePlanIsRefused(const World& source, std::span<const EntityHandle> sources, ClonePlan& plan)
{
    constexpr std::size_t kEverySize = 0;
    std::uint32_t denied = 0;
    for (bool planned = false; !planned;)
    {
        {
            const GameEngine::Memory::Testing::ScopedAllocationFault fault(
                kEverySize, denied + 1u, GameEngine::Memory::Testing::FaultRepeat::Once);
            try
            {
                planned = source.PlanClone(sources, plan);
            }
            catch (const std::bad_alloc&)
            {
                ++denied;
            }
        }
        ASSERT_EQ(source.PlanMatchesLayouts(plan), planned) << "allocation " << denied;
        World target;
        EntityRemap remap;
        ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap),
                  planned ? CloneResult::Created : CloneResult::StalePlan)
            << "allocation " << denied;
    }
    EXPECT_GT(denied, 0u) << "no allocation was denied";
}

template <typename T>
void RegisterReflected()
{
    AutoComponentRegistrar<T>::EnsureRegistered();
    ComponentFieldRegistry::Register(GetComponentTypeId<T>(), GetReflectedFields<T>(), ComponentTypeName<T>());
    const T defaults{};
    ComponentFactory::RegisterDefaultBytes(GetComponentTypeId<T>(), &defaults, sizeof(T), false);
}

// A carriage in which `rider` has the last seat of the last bench, and `owner` owns the last bench.
CloneCarriage MakeCarriage(EntityHandle owner, EntityHandle rider)
{
    RegisterReflected<CloneSeat>();
    RegisterReflected<CloneBench>();
    RegisterReflected<CloneCarriage>();
    CloneCarriage carriage;
    carriage.Benches[1].Owner = owner;
    carriage.Benches[1].Seats[1] = {2.5f, rider};
    return carriage;
}
} // namespace

TEST(CreateBatchFromWorld, CopiesEveryComponentAndRepointsEntityFields)
{
    World source;
    World target;
    RegisterCloneComponents(source);
    RegisterCloneComponents(target);
    // Offset the target's allocator so a copied, unpatched handle would not alias its copy.
    for (int i = 0; i < 7; ++i)
        target.AddComponentImmediate(target.CreateEntity(), Velocity{});
    const EntityHandle outside = source.CreateEntity();
    const std::vector<EntityHandle> sources = BuildTemplate(source, outside);

    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(sources, plan));
    EntityRemap remap;
    ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);

    const std::span<const EntityHandle> targets = remap.GetTargets();
    ASSERT_EQ(targets.size(), kTemplateSize);
    EXPECT_EQ(target.GetEntityCount(), 7u + kTemplateSize);
    for (const EntityHandle entity : targets)
        EXPECT_TRUE(target.IsValid(entity));
    ExpectCopyOf(source, sources, target, targets);
}

TEST(CreateBatchFromWorld, EachCopyPointsAtItsOwnEntities)
{
    World source;
    World target;
    RegisterCloneComponents(source);
    RegisterCloneComponents(target);
    const std::vector<EntityHandle> tree = BuildTemplate(source, source.CreateEntity());
    std::vector<EntityHandle> span = tree;
    span.insert(span.end(), tree.begin(), tree.end());
    span.insert(span.end(), tree.begin(), tree.end());

    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(span, plan));
    EntityRemap remap;
    ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);

    ASSERT_EQ(remap.GetTargets().size(), 3 * kTemplateSize);
    for (std::size_t copy = 0; copy < 3; ++copy)
        ExpectCopyOf(source, tree, target, remap.GetTargets().subspan(copy * kTemplateSize, kTemplateSize));
}

TEST(CreateBatchFromWorld, AFieldThatNamesItsOwnEntityNamesTheCopyAndANullFieldStaysNull)
{
    World source;
    World target;
    RegisterCloneComponents(source);
    RegisterCloneComponents(target);
    // Entities in the target first, so a copy's handle differs from its source's handle.
    for (int i = 0; i < 5; ++i)
        target.AddComponentImmediate(target.CreateEntity(), Velocity{});
    const EntityHandle self = source.CreateEntity();
    CloneTargets fields;
    fields.Target = self;
    fields.Others[1] = self;
    source.AddComponentImmediate(self, fields);

    const std::vector<EntityHandle> twice{self, self};
    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(twice, plan));
    EntityRemap remap;
    ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);

    ASSERT_EQ(remap.GetTargets().size(), 2u);
    for (const EntityHandle clone : remap.GetTargets())
    {
        const CloneTargets* cloned = target.GetComponent<CloneTargets>(clone);
        ASSERT_NE(cloned, nullptr);
        EXPECT_NE(clone, self);
        EXPECT_EQ(cloned->Target, clone);
        EXPECT_EQ(cloned->Others[1], clone);
        EXPECT_EQ(cloned->Others[0], EntityHandle{});
    }
}

TEST(CreateBatchFromWorld, AnEntityInAnArrayOfStructsNamesTheCopy)
{
    World source;
    World target;
    target.CreateEntity();
    const EntityHandle sources[] = {source.CreateEntity(), source.CreateEntity()};
    source.AddComponentImmediate(sources[0], MakeCarriage(sources[0], sources[1]));

    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(sources, plan));
    EntityRemap remap;
    ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);

    const CloneCarriage* copy = target.GetComponent<CloneCarriage>(remap.GetTargets()[0]);
    ASSERT_NE(copy, nullptr);
    EXPECT_EQ(copy->Benches[1].Owner, remap.GetTargets()[0]);
    EXPECT_EQ(copy->Benches[1].Seats[1].Rider, remap.GetTargets()[1]);
    EXPECT_EQ(copy->Benches[1].Seats[1].Height, 2.5f);
    EXPECT_EQ(copy->Benches[0].Seats[0].Rider, EntityHandle{});
}

TEST(CreateBatchFromWorld, RecordsOneAddedPerClonedEntity)
{
    World source;
    World target;
    RegisterCloneComponents(source);
    RegisterCloneComponents(target);
    target.EnableLifecycleEvents<Position>();
    target.EnableLifecycleEvents<CloneParentLink>();
    const std::vector<EntityHandle> sources = BuildTemplate(source, source.CreateEntity());

    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(sources, plan));
    EntityRemap remap;
    ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);
    target.SwapLifecycleEvents();

    const auto addedPositions = target.GetAdded<Position>();
    const auto addedLinks = target.GetAdded<CloneParentLink>();
    EXPECT_EQ(addedPositions.size(), kTemplateSize);
    EXPECT_EQ(addedLinks.size(), kTemplateSize - 1);
    for (const EntityHandle entity : remap.GetTargets())
        EXPECT_EQ(CountOf(addedPositions, entity), 1u);
}

TEST(CreateBatchFromWorld, EmptyPlanCreatesNothing)
{
    World source;
    World target;
    const std::size_t versionBefore = target.GetStructuralChangeVersion();

    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone({}, plan));
    EntityRemap remap;
    EXPECT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);

    EXPECT_TRUE(remap.GetTargets().empty());
    EXPECT_EQ(target.GetEntityCount(), 0u);
    EXPECT_EQ(target.GetStructuralChangeVersion(), versionBefore);
}

TEST(CreateBatchFromWorld, RefusesAPlannedEntityNoLongerAliveInTheSource)
{
    World source;
    World target;
    RegisterCloneComponents(source);
    RegisterCloneComponents(target);
    std::vector<EntityHandle> sources = BuildTemplate(source, source.CreateEntity());
    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(sources, plan));
    source.DestroyEntityImmediate(sources[7]);

    EntityRemap remap;
    EXPECT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::StalePlan);

    EXPECT_TRUE(remap.GetTargets().empty());
    EXPECT_EQ(target.GetEntityCount(), 0u);
    ClonePlan replanned;
    EXPECT_FALSE(source.PlanClone(sources, replanned));
}

// A layout migration moves fields under a plan that holds their old offsets: the plan is refused before
// anything is created, and a plan built after the migration copies every field.
TEST(CreateBatchFromWorld, RefusesAPlanBuiltBeforeALayoutMigrationOfTheSource)
{
    const std::string name = "CreateBatchFromWorldTest::MovedLink";
    const std::vector<FieldInfo> oldFields = {
        FieldInfo{"Weight", 0, sizeof(float), FieldTypeId::Float},
        FieldInfo{"Target", sizeof(float), sizeof(EntityHandle), FieldTypeId::EntityHandle}};
    const std::vector<FieldInfo> newFields = {
        FieldInfo{"Target", 0, sizeof(EntityHandle), FieldTypeId::EntityHandle},
        FieldInfo{"Weight", sizeof(EntityHandle), sizeof(float), FieldTypeId::Float}};
    constexpr std::size_t kSize = sizeof(float) + sizeof(EntityHandle);
    const ComponentTypeId type = ComponentRegistry::RegisterBlobComponent(name, kSize);
    ComponentFieldRegistry::RegisterOwned(type, oldFields, name);

    World source;
    World target;
    const std::array<EntityHandle, 2> sources = {source.CreateEntity(), source.CreateEntity()};
    constexpr float kWeight = 2.5f;
    std::array<std::byte, kSize> bytes{};
    std::memcpy(bytes.data(), &kWeight, sizeof(kWeight));
    std::memcpy(bytes.data() + sizeof(float), &sources[0], sizeof(EntityHandle));
    ASSERT_TRUE(source.SetComponentBytesImmediate(sources[1], type, bytes.data(), bytes.size()));
    ClonePlan plan;
    ASSERT_NO_FATAL_FAILURE(ExpectAnIncompletePlanIsRefused(source, sources, plan));
    ASSERT_NO_FATAL_FAILURE(ExpectAnIncompletePlanIsRefused(source, sources, plan)) << "over a plan that is right";

    ComponentFieldRegistry::RegisterOwned(type, newFields, name);
    ASSERT_TRUE(source.MigrateComponentLayout(
        ComponentLayoutChange{type, oldFields, kSize, newFields, kSize, std::vector<std::uint8_t>(kSize, 0)}));
    EntityRemap remap;
    EXPECT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::StalePlan);
    EXPECT_TRUE(remap.GetTargets().empty());
    EXPECT_EQ(target.GetEntityCount(), 0u);

    ASSERT_NO_FATAL_FAILURE(ExpectAnIncompletePlanIsRefused(source, sources, plan)) << "over a stale plan";
    ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);
    std::vector<std::uint8_t> copied;
    ASSERT_TRUE(target.CaptureComponentBytes(remap.GetTargets()[1], type, copied));
    EntityHandle copiedTarget;
    float copiedWeight = 0.0f;
    std::memcpy(&copiedTarget, copied.data(), sizeof(copiedTarget));
    std::memcpy(&copiedWeight, copied.data() + sizeof(EntityHandle), sizeof(copiedWeight));
    EXPECT_EQ(copiedTarget, remap.GetTargets()[0]);
    EXPECT_EQ(copiedWeight, kWeight);

    ComponentFieldRegistry::RegisterOwned(type, oldFields, name);
    ASSERT_TRUE(source.MigrateComponentLayout(
        ComponentLayoutChange{type, newFields, kSize, oldFields, kSize, std::vector<std::uint8_t>(kSize, 0)}));
    EXPECT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::StalePlan) << "a second migration";
}

TEST(CreateBatchFromWorld, CopiesPreservedUnknownComponentsAndFields)
{
    World source;
    World target;
    const EntityHandle entity = source.CreateEntity();
    source.AddComponentImmediate(entity, Position{4.0f, 5.0f, 6.0f});
    UnresolvedComponentStore& store = source.GetUnresolvedComponents();
    store.Add(entity, PreservedComponent{"Jumpable", {{"height", "2.5"}}});
    PreservedField field;
    field.Component = "SplineFence";
    field.Field = "grade";
    field.RawText = "steep";
    store.AddField(entity, field);
    store.NoteUnresolvedReference("0123456789abcdef", "Meshes/Fence.mesh");

    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(std::span<const EntityHandle>(&entity, 1), plan));
    EntityRemap remap;
    ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);

    const UnresolvedComponentStore* cloned = target.TryGetUnresolvedComponents();
    ASSERT_NE(cloned, nullptr);
    const EntityHandle clone = remap.GetTargets()[0];
    const auto components = cloned->Map().find(clone);
    ASSERT_NE(components, cloned->Map().end());
    ASSERT_EQ(components->second.size(), 1u);
    EXPECT_EQ(components->second[0].Name, "Jumpable");
    EXPECT_EQ(components->second[0].Props[0].second, "2.5");
    const std::vector<PreservedField>* fields = cloned->FieldsFor(clone);
    ASSERT_NE(fields, nullptr);
    ASSERT_EQ(fields->size(), 1u);
    EXPECT_EQ((*fields)[0].RawText, "steep");
    const std::string* path = cloned->FindUnresolvedReference("0123456789abcdef");
    ASSERT_NE(path, nullptr);
    EXPECT_EQ(*path, "Meshes/Fence.mesh");
}

TEST(CreateBatchFromWorld, CopiesEachRowAsAPerEntityCloneDoes)
{
    World source;
    World target;
    // The Position rows start in a target chunk with five free rows and continue past the next chunk.
    const EntityHandle first = target.CreateEntity();
    target.AddComponentImmediate(first, Position{});
    const Archetype* positionArchetype = target.GetEntityArchetype(first);
    const uint32_t capacity = positionArchetype->GetTable().GetLayout().Capacity;
    for (uint32_t i = 1; i + 5 < capacity; ++i)
        target.AddComponentImmediate(target.CreateEntity(), Position{});
    // Two archetypes over several source chunks; every seventh entity is destroyed after the
    // others are listed, so the listed rows of each archetype are not one consecutive run.
    std::vector<EntityHandle> sources;
    std::vector<EntityHandle> spacers;
    for (uint32_t i = 0; i < 3 * capacity; ++i)
    {
        const EntityHandle entity = source.CreateEntity();
        source.AddComponentImmediate(entity, Position{static_cast<float32>(i), 0.5f, -static_cast<float32>(i)});
        if (i % 3 == 0)
            source.AddComponentImmediate(entity, Velocity{1.0f, static_cast<float32>(i), 2.0f});
        (i % 7 == 3 ? spacers : sources).push_back(entity);
    }
    for (const EntityHandle spacer : spacers)
        source.DestroyEntityImmediate(spacer);

    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(sources, plan));
    EntityRemap remap;
    ASSERT_EQ(target.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);

    const std::span<const EntityHandle> targets = remap.GetTargets();
    ASSERT_EQ(targets.size(), sources.size());
    for (std::size_t i = 0; i < sources.size(); ++i)
    {
        const EntityHandle clone = source.CloneEntityBytes(sources[i]);
        ExpectSameBytes<Position>(source, clone, target, targets[i], i);
        ExpectSameBytes<Velocity>(source, clone, target, targets[i], i);
    }
}

// A save writes the lines of the source, so it writes the same lines for the copy.
TEST(CloneEntityBytes, TheCopyHasTheKeptSceneDataOfItsSource)
{
    World world;
    const EntityHandle source = world.CreateEntity();
    const EntityHandle door = world.CreateEntity();
    world.AddComponentImmediate(source, Position{1.0f, 2.0f, 3.0f});
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(source, PreservedComponent{"Jumpable", {{"Height", "2.0"}}});
    PreservedField refused{"Position", "Y", "@@", GetComponentTypeId<Position>(), sizeof(float32)};
    refused.NamedEntities = {{"door", door}};
    store.AddField(source, refused);
    PreservedField waiting{"Position", "W", "7", GetComponentTypeId<Position>()};
    waiting.AwaitsField = true;
    store.AddField(source, waiting);

    const EntityHandle copy = world.CloneEntityBytes(source);

    ASSERT_TRUE(store.Map().contains(copy));
    ASSERT_EQ(store.Map().at(copy).size(), 1u);
    EXPECT_EQ(store.Map().at(copy).front().Name, "Jumpable");
    const std::vector<PreservedField>* lines = store.FieldsFor(copy);
    ASSERT_NE(lines, nullptr);
    ASSERT_EQ(lines->size(), 2u);
    EXPECT_EQ((*lines)[0].RawText, "@@");
    EXPECT_EQ((*lines)[0].NamedEntities, refused.NamedEntities);
    EXPECT_EQ((*lines)[1].Field, "W");
    EXPECT_TRUE((*lines)[1].AwaitsField);
    EXPECT_EQ(store.FieldsFor(source)->size(), 2u);
}

TEST(ClearEntityReferences, ClearsEachFieldAndKeptNameOfAHolderThatNamesATarget)
{
    World world;
    RegisterCloneComponents(world);
    const EntityHandle root = world.CreateEntity();
    const EntityHandle door = world.CreateEntity();
    const EntityHandle holder = world.CreateEntity();
    const EntityHandle bystander = world.CreateEntity();
    CloneTargets targets;
    targets.Weight = 1.5f;
    targets.Target = door;
    targets.Others[0] = door;
    targets.Others[1] = root;
    world.AddComponentImmediate(holder, targets);
    world.AddComponentImmediate(holder, CloneParentLink{1, door});
    world.AddComponentImmediate(bystander, targets);
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(holder, PreservedComponent{"Jumpable", {{"target", "\"door\""}}, {{"door", door}, {"root", root}}});
    PreservedField field;
    field.Component = "CloneTargets";
    field.Field = "later";
    field.AwaitsField = true;
    field.NamedEntities = {{"door", door}};
    store.AddField(holder, field);

    const EntityHandle cleared[] = {door};
    world.ClearEntityReferences(std::span<const EntityHandle>(&holder, 1), cleared);

    const CloneTargets* fields = world.GetComponent<CloneTargets>(holder);
    ASSERT_NE(fields, nullptr);
    EXPECT_FALSE(fields->Target.IsValid());
    EXPECT_FALSE(fields->Others[0].IsValid());
    EXPECT_EQ(fields->Others[1], root);
    EXPECT_EQ(fields->Weight, 1.5f);
    EXPECT_EQ(world.GetComponent<CloneParentLink>(holder)->Parent, door) << "the parent relation is not changed";
    EXPECT_EQ(world.GetComponent<CloneTargets>(bystander)->Target, door) << "an entity that is no holder keeps its field";
    const auto kept = store.Map().find(holder);
    ASSERT_NE(kept, store.Map().end());
    EXPECT_FALSE(kept->second[0].NamedEntities[0].second.IsValid());
    EXPECT_EQ(kept->second[0].NamedEntities[1].second, root);
    EXPECT_FALSE((*store.FieldsFor(holder))[0].NamedEntities[0].second.IsValid());
}

// A car that is copied with its door and beside its garage: the copy opens its own door and drives to the same garage.
TEST(RedirectEntityReferences, ACopyNamesTheCopiesAndEveryOtherEntityAsBefore)
{
    World world;
    RegisterCloneComponents(world);
    const EntityHandle garage = world.CreateEntity();
    const EntityHandle car = world.CreateEntity();
    const EntityHandle door = world.CreateEntity();
    CloneTargets targets;
    targets.Target = garage;
    targets.Others[0] = door;
    targets.Others[1] = car;
    world.AddComponentImmediate(car, targets);
    world.AddComponentImmediate(car, CloneParentLink{1, door});
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(car, PreservedComponent{"Jumpable", {{"target", "\"door\""}}, {{"door", door}, {"garage", garage}}});
    PreservedField line{"CloneTargets", "extra", "[\"door\", \"garage\"]"};
    line.AwaitsField = true;
    line.NamedEntities = {{"door", door}, {"garage", garage}};
    store.AddField(car, line);
    const EntityHandle originals[] = {car, door};
    const EntityHandle copies[] = {world.CloneEntityBytes(car), world.CloneEntityBytes(door)};

    world.RedirectEntityReferences(originals, copies);

    const CloneTargets* copied = world.GetComponent<CloneTargets>(copies[0]);
    ASSERT_NE(copied, nullptr);
    EXPECT_EQ(copied->Target, garage);
    EXPECT_EQ(copied->Others[0], copies[1]);
    EXPECT_EQ(copied->Others[1], copies[0]);
    EXPECT_EQ(world.GetComponent<CloneParentLink>(copies[0])->Parent, door) << "the parent relation is not changed";
    const auto kept = store.Map().find(copies[0]);
    ASSERT_NE(kept, store.Map().end());
    EXPECT_EQ(kept->second[0].NamedEntities[0].second, copies[1]);
    EXPECT_EQ(kept->second[0].NamedEntities[1].second, garage);
    const std::vector<PreservedField>* keptLines = store.FieldsFor(copies[0]);
    ASSERT_TRUE(keptLines && keptLines->size() == 1u);
    EXPECT_EQ(keptLines->front().NamedEntities[0].second, copies[1]);
    EXPECT_EQ(keptLines->front().NamedEntities[1].second, garage);
    EXPECT_EQ(world.GetComponent<CloneTargets>(car)->Others[0], door) << "the original changed";
    EXPECT_EQ(store.Map().at(car)[0].NamedEntities[0].second, door) << "the original changed";
}

TEST(RedirectEntityReferences, AnEntityInAnArrayOfStructsNamesTheCopy)
{
    World world;
    const EntityHandle originals[] = {world.CreateEntity(), world.CreateEntity()};
    world.AddComponentImmediate(originals[0], MakeCarriage(originals[0], originals[1]));
    const EntityHandle copies[] = {world.CloneEntityBytes(originals[0]), world.CloneEntityBytes(originals[1])};

    world.RedirectEntityReferences(originals, copies);

    const CloneBench& bench = world.GetComponent<CloneCarriage>(copies[0])->Benches[1];
    EXPECT_EQ(bench.Owner, copies[0]);
    EXPECT_EQ(bench.Seats[1].Rider, copies[1]);
    EXPECT_EQ(bench.Seats[1].Height, 2.5f);
    EXPECT_EQ(world.GetComponent<CloneCarriage>(originals[0])->Benches[1].Seats[1].Rider, originals[1]);
}

TEST(ClearEntityReferences, ClearsAnEntityInAnArrayOfStructs)
{
    World world;
    const EntityHandle owner = world.CreateEntity();
    const EntityHandle rider = world.CreateEntity();
    const EntityHandle holder = world.CreateEntity();
    world.AddComponentImmediate(holder, MakeCarriage(owner, rider));

    world.ClearEntityReferences({&holder, 1}, {&rider, 1});

    const CloneBench& bench = world.GetComponent<CloneCarriage>(holder)->Benches[1];
    EXPECT_FALSE(bench.Seats[1].Rider.IsValid());
    EXPECT_EQ(bench.Seats[1].Height, 2.5f);
    EXPECT_EQ(bench.Owner, owner);
}

TEST(ClearEntityReferences, KeepsAParentRelationThatIsAReflectedField)
{
    AutoComponentRegistrar<ReflectedParentLink>::EnsureRegistered();
    static const std::array<FieldInfo, 1> kFields = {
        FieldInfo{"Parent", 0, sizeof(EntityHandle), FieldTypeId::EntityHandle}};
    ComponentFieldRegistry::Register(GetComponentTypeId<ReflectedParentLink>(), kFields, "ReflectedParentLink");
    World world;
    world.SetParentRelation(GetComponentTypeId<ReflectedParentLink>(), 0);
    const EntityHandle parent = world.CreateEntity();
    const EntityHandle child = world.CreateEntity();
    world.AddComponentImmediate(child, ReflectedParentLink{parent});

    world.ClearEntityReferences(std::span<const EntityHandle>(&child, 1), std::span<const EntityHandle>(&parent, 1));

    EXPECT_EQ(world.GetComponent<ReflectedParentLink>(child)->Parent, parent);
}
