// World::MigrateComponentLayout — hot-reload schema migration for placed components.
//
// When a user edits a component struct (adds / reorders a field) that is already placed on
// entities, the next reload changes its byte layout. These tests exercise the migration in
// isolation (no DLL reload): register a type-erased blob component + field table, place it,
// then call MigrateComponentLayout with old/new field tables and assert that same-named fields
// survive (by name+type+size, moved to their new offsets) and appended fields take their
// default — and that neighbours sharing the chunk are not corrupted.

#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Reflection.h"
#include "ECS/RequiredComponents.h"
#include "ECS/World.h"
#include "WorldTestAccess.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine::ECS;

namespace
{
FieldInfo FloatField(std::string_view name, std::uint32_t offset)
{
    // Positional init is {Name, Offset, Size, Type, AssetCategory}; Flags is a
    // defaulted trailing member (None) since AssetCategory was inserted.
    return FieldInfo{name, offset, 4u, FieldTypeId::Float};
}

std::vector<std::uint8_t> Bytes(const float* data, std::size_t count)
{
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    return std::vector<std::uint8_t>(p, p + count * sizeof(float));
}

// A singleton's type as the old build lays it out, and as the reloaded build does.
struct OldBuildSingleton
{
    float Kept = 0.0f;
    float Dropped = 0.0f;
};
struct NewBuildSingleton
{
    float Added = 9.0f;
    float Kept = 0.0f;
    float AddedLast = 7.0f;
};
} // namespace

// Both builds compile one type name, so both layouts have one component type id.
template <>
consteval std::uint64_t GameEngine::ECS::ComponentTypeHash<::NewBuildSingleton>()
{
    return ComponentTypeHash<::OldBuildSingleton>();
}

namespace
{
constexpr ComponentTypeId kSingletonType = GetComponentTypeId<OldBuildSingleton>();
static_assert(kSingletonType == GetComponentTypeId<NewBuildSingleton>());
static_assert(sizeof(NewBuildSingleton) > sizeof(OldBuildSingleton));

// What a reload that compiles NewBuildSingleton in place of OldBuildSingleton does to the live worlds.
bool ReloadSingletonType(World& world)
{
    const NewBuildSingleton defaults;
    const float defaultFields[] = {defaults.Added, defaults.Kept, defaults.AddedLast};
    return World::MigrateComponentLayoutAcrossWorlds(
        world, ComponentLayoutChange{kSingletonType,
                                     {FloatField("Kept", offsetof(OldBuildSingleton, Kept)),
                                      FloatField("Dropped", offsetof(OldBuildSingleton, Dropped))},
                                     sizeof(OldBuildSingleton),
                                     {FloatField("Added", offsetof(NewBuildSingleton, Added)),
                                      FloatField("Kept", offsetof(NewBuildSingleton, Kept)),
                                      FloatField("AddedLast", offsetof(NewBuildSingleton, AddedLast))},
                                     sizeof(NewBuildSingleton),
                                     Bytes(defaultFields, std::size(defaultFields))});
}

void ExpectSingleton(const World& world, const NewBuildSingleton& expected)
{
    const NewBuildSingleton* value = world.GetSingleton<NewBuildSingleton>();
    ASSERT_NE(value, nullptr);
    EXPECT_FLOAT_EQ(value->Added, expected.Added);
    EXPECT_FLOAT_EQ(value->Kept, expected.Kept);
    EXPECT_FLOAT_EQ(value->AddedLast, expected.AddedLast);
}
} // namespace

// Appending a field (12B -> 16B) keeps the three existing fields (including a chunk neighbour's)
// and gives the new field its registered default.
TEST(ComponentMigrationTest, AppendedFieldDefaultsAndPreservesExisting)
{
    World world(nullptr);

    const std::string name = "MigTest::Appended";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 12);
    ASSERT_NE(id, 0u);
    std::vector<FieldInfo> oldFields = {FloatField("A", 0), FloatField("B", 4), FloatField("C", 8)};
    ComponentFieldRegistry::Register(id, oldFields, name);

    auto place = [&](float a, float b, float c) {
        EntityHandle e = world.CreateEntity();
        const float v[3] = {a, b, c};
        EXPECT_TRUE(world.SetComponentBytesImmediate(e, id, v, sizeof(v)));
        return e;
    };
    const EntityHandle e1 = place(1.0f, 2.0f, 3.0f);
    const EntityHandle e2 = place(10.0f, 20.0f, 30.0f); // shares the chunk with e1

    std::vector<FieldInfo> newFields = {FloatField("A", 0), FloatField("B", 4), FloatField("C", 8),
                                        FloatField("D", 12)};
    const float defaults[4] = {0.0f, 0.0f, 0.0f, 7.0f}; // D's default
    ComponentLayoutChange change{id, oldFields, 12, newFields, 16, Bytes(defaults, 4)};
    world.MigrateComponentLayout(change);

    ASSERT_NE(ComponentRegistry::GetHandler(id), nullptr);
    EXPECT_EQ(ComponentRegistry::GetHandler(id)->GetComponentSize(), 16u);

    auto check = [&](EntityHandle e, float a, float b, float c) {
        std::vector<std::uint8_t> bytes;
        ASSERT_TRUE(world.CaptureComponentBytes(e, id, bytes));
        ASSERT_EQ(bytes.size(), 16u);
        const float* f = reinterpret_cast<const float*>(bytes.data());
        EXPECT_FLOAT_EQ(f[0], a);
        EXPECT_FLOAT_EQ(f[1], b);
        EXPECT_FLOAT_EQ(f[2], c);
        EXPECT_FLOAT_EQ(f[3], 7.0f); // appended field took its default
    };
    check(e1, 1.0f, 2.0f, 3.0f);
    check(e2, 10.0f, 20.0f, 30.0f); // neighbour intact
}

// Removing a field (16B -> 12B) drops its value and carries the survivors to their new offsets.
TEST(ComponentMigrationTest, RemovedFieldDroppedSurvivorsCarried)
{
    World world(nullptr);

    const std::string name = "MigTest::Removed";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 16);
    ASSERT_NE(id, 0u);
    std::vector<FieldInfo> oldFields = {FloatField("A", 0), FloatField("B", 4), FloatField("C", 8),
                                        FloatField("D", 12)};
    ComponentFieldRegistry::Register(id, oldFields, name);

    const EntityHandle e = world.CreateEntity();
    const float v[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    ASSERT_TRUE(world.SetComponentBytesImmediate(e, id, v, sizeof(v)));

    // Reload drops B; survivors compact down.
    std::vector<FieldInfo> newFields = {FloatField("A", 0), FloatField("C", 4), FloatField("D", 8)};
    const float defaults[3] = {0.0f, 0.0f, 0.0f};
    world.MigrateComponentLayout(ComponentLayoutChange{id, oldFields, 16, newFields, 12, Bytes(defaults, 3)});

    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(e, id, bytes));
    ASSERT_EQ(bytes.size(), 12u);
    const float* f = reinterpret_cast<const float*>(bytes.data());
    EXPECT_FLOAT_EQ(f[0], 1.0f); // A carried
    EXPECT_FLOAT_EQ(f[1], 3.0f); // C moved down over dropped B
    EXPECT_FLOAT_EQ(f[2], 4.0f); // D moved down
}

// A same-named field whose type changed is RESET to its default (never a raw byte copy);
// same-typed neighbours still carry.
TEST(ComponentMigrationTest, TypeChangedFieldResetsNeighboursCarry)
{
    World world(nullptr);

    const std::string name = "MigTest::Retyped";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 12);
    ASSERT_NE(id, 0u);
    std::vector<FieldInfo> oldFields = {FloatField("A", 0), FloatField("B", 4), FloatField("C", 8)};
    ComponentFieldRegistry::Register(id, oldFields, name);

    const EntityHandle e = world.CreateEntity();
    const float v[3] = {1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(world.SetComponentBytesImmediate(e, id, v, sizeof(v)));

    // Reload retypes B (Float -> Int32, same size, same offset). Its float bits
    // must NOT be reinterpreted as an int; it takes the new default (7).
    std::vector<FieldInfo> newFields = {FloatField("A", 0),
                                        FieldInfo{"B", 4, 4u, FieldTypeId::Int32}, FloatField("C", 8)};
    float defaults[3] = {0.0f, 0.0f, 0.0f};
    reinterpret_cast<std::int32_t*>(defaults)[1] = 7;
    world.MigrateComponentLayout(ComponentLayoutChange{id, oldFields, 12, newFields, 12, Bytes(defaults, 3)});

    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(e, id, bytes));
    ASSERT_EQ(bytes.size(), 12u);
    const float* f = reinterpret_cast<const float*>(bytes.data());
    EXPECT_FLOAT_EQ(f[0], 1.0f); // A carried
    EXPECT_EQ(reinterpret_cast<const std::int32_t*>(bytes.data())[1], 7) << "retyped field takes its default";
    EXPECT_FLOAT_EQ(f[2], 3.0f); // C carried
}

// A singleton is stored beside the archetypes. A reload that makes its type larger gives it a block of the new
// size with the same carry as a row, so a read and a write by the reloaded code stay inside the block.
TEST(ComponentMigrationTest, ASingletonFollowsItsTypesNewLayout)
{
    constexpr float kKept = 3.0f;
    World world(nullptr);
    world.SetSingleton(OldBuildSingleton{.Kept = kKept, .Dropped = 4.0f});

    EXPECT_TRUE(ReloadSingletonType(world));

    // The accesses below are inside the block only at this size.
    ASSERT_EQ(WorldTestAccess::SingletonBlockSize(world, kSingletonType), sizeof(NewBuildSingleton));
    ExpectSingleton(world, NewBuildSingleton{.Kept = kKept});

    const NewBuildSingleton written{.Added = 10.0f, .Kept = 11.0f, .AddedLast = 12.0f};
    world.SetSingleton(written);
    ExpectSingleton(world, written);
}

// A set always leaves a block of its own type's size, also when no migration ran between two layouts. Until that set, a
// larger block is not read as the smaller type: its fields have other offsets.
TEST(ComponentMigrationTest, ASetOfAnotherSizeReplacesTheSingletonsBlock)
{
    World world(nullptr);
    world.SetSingleton(NewBuildSingleton{});
    EXPECT_EQ(world.GetSingleton<OldBuildSingleton>(), nullptr);
    EXPECT_FALSE(world.HasSingleton<OldBuildSingleton>());

    world.SetSingleton(OldBuildSingleton{.Kept = 3.0f, .Dropped = 4.0f});

    EXPECT_EQ(WorldTestAccess::SingletonBlockSize(world, kSingletonType), sizeof(OldBuildSingleton));
    const OldBuildSingleton* value = world.GetSingleton<OldBuildSingleton>();
    ASSERT_NE(value, nullptr);
    EXPECT_FLOAT_EQ(value->Kept, 3.0f);
    EXPECT_FLOAT_EQ(value->Dropped, 4.0f);
}

// The reloaded code can set a singleton before the worlds migrate. That value has the new layout already.
TEST(ComponentMigrationTest, ASingletonSetByTheReloadedCodeKeepsItsValue)
{
    World world(nullptr);
    world.SetSingleton(NewBuildSingleton{});
    world.SetSingleton(OldBuildSingleton{.Kept = 3.0f, .Dropped = 4.0f});
    // The larger write below stays inside its block only when a set replaces a block of another size.
    ASSERT_EQ(WorldTestAccess::SingletonBlockSize(world, kSingletonType), sizeof(OldBuildSingleton));
    const NewBuildSingleton written{.Added = 10.0f, .Kept = 11.0f, .AddedLast = 12.0f};
    world.SetSingleton(written);

    ReloadSingletonType(world);

    ASSERT_EQ(WorldTestAccess::SingletonBlockSize(world, kSingletonType), sizeof(NewBuildSingleton));
    ExpectSingleton(world, written);
}

// Reloaded code that reads before the worlds migrate gets no pointer to a block of the old size. The migration
// still converts that block.
TEST(ComponentMigrationTest, AReadBeforeTheMigrationFindsNoSingleton)
{
    constexpr float kKept = 3.0f;
    World world(nullptr);
    world.SetSingleton(OldBuildSingleton{.Kept = kKept, .Dropped = 4.0f});

    EXPECT_EQ(world.GetSingleton<NewBuildSingleton>(), nullptr);
    EXPECT_EQ(std::as_const(world).GetSingleton<NewBuildSingleton>(), nullptr);
    EXPECT_FALSE(world.HasSingleton<NewBuildSingleton>());

    ReloadSingletonType(world);

    ASSERT_EQ(WorldTestAccess::SingletonBlockSize(world, kSingletonType), sizeof(NewBuildSingleton));
    EXPECT_TRUE(world.HasSingleton<NewBuildSingleton>());
    ExpectSingleton(world, NewBuildSingleton{.Kept = kKept});
}

// Reordering fields (same 12B size) carries each value to its new offset (matched by name).
TEST(ComponentMigrationTest, ReorderedFieldsPreservedByName)
{
    World world(nullptr);

    const std::string name = "MigTest::Reorder";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 12);
    ASSERT_NE(id, 0u);
    std::vector<FieldInfo> oldFields = {FloatField("X", 0), FloatField("Y", 4), FloatField("Z", 8)};
    ComponentFieldRegistry::Register(id, oldFields, name);

    const EntityHandle e = world.CreateEntity();
    const float v[3] = {1.0f, 2.0f, 3.0f}; // X=1, Y=2, Z=3
    ASSERT_TRUE(world.SetComponentBytesImmediate(e, id, v, sizeof(v)));

    // Reload reorders to Z, Y, X (same size). New defaults are all zero.
    std::vector<FieldInfo> newFields = {FloatField("Z", 0), FloatField("Y", 4), FloatField("X", 8)};
    const float defaults[3] = {0.0f, 0.0f, 0.0f};
    world.MigrateComponentLayout(ComponentLayoutChange{id, oldFields, 12, newFields, 12, Bytes(defaults, 3)});

    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(e, id, bytes));
    ASSERT_EQ(bytes.size(), 12u);
    const float* f = reinterpret_cast<const float*>(bytes.data());
    EXPECT_FLOAT_EQ(f[0], 3.0f); // Z moved to offset 0
    EXPECT_FLOAT_EQ(f[1], 2.0f); // Y stayed at offset 4
    EXPECT_FLOAT_EQ(f[2], 1.0f); // X moved to offset 8
}

namespace
{
// A required component as the old build lays it out, and as the reloaded build does.
struct RelaidRequirement
{
    float Kept = 1.5f;
};
struct ReloadedRequirement
{
    float Added = 9.0f;
    float Kept = 2.5f;
};
struct NeedsRelaidRequirement
{
    std::uint64_t Value = 0;
};
struct BesideRelaidRequirement
{
    float Value = 0.0f;
};
} // namespace

template <>
struct GameEngine::ECS::Detail::RequiredComponents<::NeedsRelaidRequirement>
{
    using type = TypeList<::RelaidRequirement>;
};

namespace
{
template <typename T>
std::vector<std::uint8_t> DefaultBytes()
{
    const T value{};
    std::vector<std::uint8_t> bytes(sizeof(T));
    std::memcpy(bytes.data(), &value, sizeof(T));
    return bytes;
}

// Gives RelaidRequirement the layout of ReloadedRequirement while it lives. The registry is shared by
// every test of the process, so the old layout comes back at the end.
class RequirementRelayout
{
  public:
    explicit RequirementRelayout(World& world) : m_World(world)
    {
        World::MigrateComponentLayoutAcrossWorlds(
            m_World, ComponentLayoutChange{Type(), OldFields(), sizeof(RelaidRequirement), NewFields(),
                                           sizeof(ReloadedRequirement), DefaultBytes<ReloadedRequirement>()});
    }
    ~RequirementRelayout()
    {
        World::MigrateComponentLayoutAcrossWorlds(
            m_World, ComponentLayoutChange{Type(), NewFields(), sizeof(ReloadedRequirement), OldFields(),
                                           sizeof(RelaidRequirement), DefaultBytes<RelaidRequirement>()});
    }
    RequirementRelayout(const RequirementRelayout&) = delete;
    RequirementRelayout& operator=(const RequirementRelayout&) = delete;

  private:
    static ComponentTypeId Type() { return GetComponentTypeId<RelaidRequirement>(); }
    static std::vector<FieldInfo> OldFields()
    {
        return {FloatField("Kept", offsetof(RelaidRequirement, Kept))};
    }
    static std::vector<FieldInfo> NewFields()
    {
        return {FloatField("Added", offsetof(ReloadedRequirement, Added)),
                FloatField("Kept", offsetof(ReloadedRequirement, Kept))};
    }

    World& m_World;
};

// The requirement of `entity`, read at the stride of its column: a typed read uses the old size.
std::optional<ReloadedRequirement> ReadReloadedRequirement(const World& world, EntityHandle entity)
{
    for (const Archetype* archetype : world.GetAllArchetypes())
    {
        if (!archetype->HasTable())
            continue;
        const ArchetypeTable& table = archetype->GetTable();
        const int column = table.FindColumnIndex(GetComponentTypeId<RelaidRequirement>());
        if (column < 0 || table.GetLayout().Columns[column].Size != sizeof(ReloadedRequirement))
            continue;
        for (const ArchetypeChunk& chunk : table.GetChunks())
        {
            for (std::uint32_t row = 0; row < chunk.GetCount(); ++row)
            {
                if (chunk.GetEntityHandles()[row] != entity)
                    continue;
                ReloadedRequirement value;
                std::memcpy(&value, chunk.GetComponentRaw(column, row), sizeof(value));
                return value;
            }
        }
    }
    return std::nullopt;
}

void ExpectReloadedRequirement(const World& world, EntityHandle entity, float added, float kept)
{
    const std::optional<ReloadedRequirement> value = ReadReloadedRequirement(world, entity);
    ASSERT_TRUE(value.has_value());
    EXPECT_FLOAT_EQ(value->Added, added);
    EXPECT_FLOAT_EQ(value->Kept, kept);
}

void ExpectSupplied(World& world, EntityHandle entity, std::uint64_t needs, float beside)
{
    const auto* needsValue = world.GetComponent<NeedsRelaidRequirement>(entity);
    const auto* besideValue = world.GetComponent<BesideRelaidRequirement>(entity);
    ASSERT_NE(needsValue, nullptr);
    ASSERT_NE(besideValue, nullptr);
    EXPECT_EQ(needsValue->Value, needs);
    EXPECT_FLOAT_EQ(besideValue->Value, beside);
}
} // namespace

// The default that a requirement starts with is recorded when its requirer registers. A relayout
// replaces it: a column added after the reload holds the reloaded type's default, on an add and on a creation.
TEST(ComponentMigrationTest, ARequirementAddedAfterARelayoutStartsAtItsNewDefault)
{
    World world;
    world.CreateBatchHandle(1, NeedsRelaidRequirement{});
    const RequirementRelayout relayout(world);

    const EntityHandle added = world.CreateEntity();
    world.AddComponentImmediate(added, NeedsRelaidRequirement{});
    const ReloadedRequirement expected;
    ExpectReloadedRequirement(world, added, expected.Added, expected.Kept);

    const std::vector<EntityHandle> created = world.CreateBatchHandle(2, NeedsRelaidRequirement{});
    ASSERT_EQ(created.size(), 2u);
    for (const EntityHandle entity : created)
        ExpectReloadedRequirement(world, entity, expected.Added, expected.Kept);
}

// CreateHandle keeps the column offsets of its archetype between calls. A relayout of one column moves
// the others, so the next handle of the same types must not be written at the kept offsets.
TEST(ComponentMigrationTest, AHandleCreatedAfterARelayoutHoldsEveryComponent)
{
    constexpr std::uint64_t kBeforeNeeds = 11;
    constexpr std::uint64_t kAfterNeeds = 22;
    constexpr float kBeforeBeside = 33.0f;
    constexpr float kAfterBeside = 44.0f;

    World world;
    const EntityHandle before =
        world.CreateHandle(NeedsRelaidRequirement{kBeforeNeeds}, BesideRelaidRequirement{kBeforeBeside});
    const RequirementRelayout relayout(world);
    const EntityHandle after =
        world.CreateHandle(NeedsRelaidRequirement{kAfterNeeds}, BesideRelaidRequirement{kAfterBeside});

    const ReloadedRequirement reloaded;
    {
        SCOPED_TRACE("the entity created before the relayout");
        ExpectSupplied(world, before, kBeforeNeeds, kBeforeBeside);
        ExpectReloadedRequirement(world, before, reloaded.Added, RelaidRequirement{}.Kept);
    }
    {
        SCOPED_TRACE("the entity created after the relayout");
        ExpectSupplied(world, after, kAfterNeeds, kAfterBeside);
        ExpectReloadedRequirement(world, after, reloaded.Added, reloaded.Kept);
    }
}
