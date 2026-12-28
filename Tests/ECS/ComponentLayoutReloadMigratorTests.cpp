// ComponentLayoutReloadMigrator — the native-reload half of the S8 layout
// migration (C12 module reload family). The migrator brackets a module load:
// snapshot field tables + sizes (owned name copies) before the new DLL
// overwrites the registries, then re-pack placed instances of every component
// whose layout changed. These tests drive the bracket at the registry level
// (no DLL): re-registering a field table + default bytes between Snapshot and
// Migrate IS what a reloaded module's registrars do.

#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentLayoutReloadMigrator.h"
#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/OwnedFieldTable.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/Reflection.h"
#include "ECS/World.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine::ECS;

namespace
{
struct StampScope
{
    StampScope(std::string_view moduleId, std::uint64_t generation)
    {
        SetActiveRegistrationModule(moduleId, generation);
    }
    ~StampScope() { ClearActiveRegistrationModule(); }
};

FieldInfo FloatField(std::string_view name, std::uint32_t offset)
{
    return FieldInfo{name, offset, 4u, FieldTypeId::Float};
}

std::vector<float> Floats(const World& world, EntityHandle e, ComponentTypeId id, std::size_t count)
{
    std::vector<std::uint8_t> bytes;
    if (!const_cast<World&>(world).CaptureComponentBytes(e, id, bytes) || bytes.size() < count * sizeof(float))
        return {};
    std::vector<float> out(count);
    std::memcpy(out.data(), bytes.data(), count * sizeof(float));
    return out;
}
} // namespace

// A reflected component's relayout carries same-named fields, defaults the new
// one, and a re-fired after-hook (the optimistic-load double fire) is a no-op.
TEST(ComponentLayoutReloadMigratorTest, ReflectedComponentCarriesByNameAndIsIdempotent)
{
    World world(nullptr);
    const std::string name = "MigratorTest::Reflected";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 12);
    ASSERT_NE(id, 0u);

    std::vector<FieldInfo> oldFields = {FloatField("A", 0), FloatField("B", 4), FloatField("C", 8)};
    ComponentFieldRegistry::RegisterOwned(id, oldFields, name);
    const float oldDefaults[3] = {0.0f, 0.0f, 0.0f};
    ComponentFactory::RegisterDefaultBytes(id, oldDefaults, sizeof(oldDefaults), /*addable=*/false);

    const EntityHandle e = world.CreateEntity();
    const float v[3] = {1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(world.SetComponentBytesImmediate(e, id, v, sizeof(v)));

    ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts(); // before-hook

    // "New DLL" registrars: B dropped, D appended, A/C keep their names.
    std::vector<FieldInfo> newFields = {FloatField("A", 0), FloatField("C", 4), FloatField("D", 8)};
    ComponentFieldRegistry::RegisterOwned(id, newFields, name);
    const float newDefaults[3] = {0.0f, 0.0f, 9.0f};
    ComponentFactory::RegisterDefaultBytes(id, newDefaults, sizeof(newDefaults), /*addable=*/false);

    const std::vector<ComponentTypeId> migrated = migrator.MigrateChangedLayouts(world);
    ASSERT_EQ(migrated.size(), 1u);
    EXPECT_EQ(migrated[0], id);

    const std::vector<float> f = Floats(world, e, id, 3);
    ASSERT_EQ(f.size(), 3u);
    EXPECT_FLOAT_EQ(f[0], 1.0f); // A carried
    EXPECT_FLOAT_EQ(f[1], 3.0f); // C carried to its new offset
    EXPECT_FLOAT_EQ(f[2], 9.0f); // D default-initialized

    // Double fire must not re-remap the already-migrated bytes.
    EXPECT_TRUE(migrator.MigrateChangedLayouts(world).empty());
    const std::vector<float> f2 = Floats(world, e, id, 3);
    ASSERT_EQ(f2.size(), 3u);
    EXPECT_FLOAT_EQ(f2[0], 1.0f);
    EXPECT_FLOAT_EQ(f2[1], 3.0f);
    EXPECT_FLOAT_EQ(f2[2], 9.0f);
}

// A component with default bytes but no field table cannot carry fields: a
// size change resets every placed instance to the new defaults (loudly).
TEST(ComponentLayoutReloadMigratorTest, NoFieldTableSizeChangeResetsToDefaults)
{
    World world(nullptr);
    const std::string name = "MigratorTest::Opaque";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 8);
    ASSERT_NE(id, 0u);
    const float oldDefaults[2] = {0.0f, 0.0f};
    ComponentFactory::RegisterDefaultBytes(id, oldDefaults, sizeof(oldDefaults), /*addable=*/false);

    const EntityHandle e = world.CreateEntity();
    const float v[2] = {1.0f, 2.0f};
    ASSERT_TRUE(world.SetComponentBytesImmediate(e, id, v, sizeof(v)));

    ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();

    const float newDefaults[3] = {5.0f, 6.0f, 7.0f}; // grew to 12B, still no field table
    ComponentFactory::RegisterDefaultBytes(id, newDefaults, sizeof(newDefaults), /*addable=*/false);

    ASSERT_EQ(migrator.MigrateChangedLayouts(world).size(), 1u);
    const std::vector<float> f = Floats(world, e, id, 3);
    ASSERT_EQ(f.size(), 3u);
    EXPECT_FLOAT_EQ(f[0], 5.0f); // no names to match — full reset to defaults
    EXPECT_FLOAT_EQ(f[1], 6.0f);
    EXPECT_FLOAT_EQ(f[2], 7.0f);
}

namespace
{
// Typed (non-blob) components for the module-typed coverage tests. Trivially
// copyable + standard layout, as the Component concept requires.
struct TypedReloadComp
{
    float A = 1.5f;
    float B = 2.5f;
};
struct TypedNeighborComp
{
    std::int32_t Sentinel = 0;
};
struct EngineTypedComp
{
    float Value = 0.0f;
};
} // namespace

// RegisterComponent<T> under a module bracket must record default bytes —
// the type joins ComponentFactory::DefaultByteTypes() (= the migration set)
// with no author action. Engine (unstamped) registrations stay out.
TEST(ComponentLayoutReloadMigratorTest, ModuleTypedRegistrationJoinsMigrationSet)
{
    // Unstamped: engine-style registration records nothing.
    ComponentRegistry::RegisterComponent<EngineTypedComp>("MigratorTest::EngineTyped");
    std::vector<std::uint8_t> bytes;
    EXPECT_FALSE(
        ComponentFactory::GetDefaultBytes(GetComponentTypeId<EngineTypedComp>(), bytes))
        << "engine components cannot reload — they must stay out of the migration set";

    // Module-stamped: defaults recorded automatically at sizeof(T).
    {
        StampScope stamp("TypedPack", 1);
        ComponentRegistry::RegisterComponent<TypedReloadComp>("MigratorTest::TypedReload");
    }
    const ComponentTypeId id = GetComponentTypeId<TypedReloadComp>();
    ASSERT_TRUE(ComponentFactory::GetDefaultBytes(id, bytes));
    ASSERT_EQ(bytes.size(), sizeof(TypedReloadComp));
    const TypedReloadComp expected{};
    EXPECT_EQ(std::memcmp(bytes.data(), &expected, sizeof(expected)), 0)
        << "recorded bytes must be the default-constructed instance";

    // Reload re-own (newer generation) refreshes the recorded defaults.
    {
        StampScope stamp("TypedPack", 2);
        ComponentRegistry::RegisterComponent<TypedReloadComp>("MigratorTest::TypedReload");
    }
    ASSERT_TRUE(ComponentFactory::GetDefaultBytes(id, bytes));
    EXPECT_EQ(bytes.size(), sizeof(TypedReloadComp));
}

// The corruption scenario from the C12 findings: a typed-only module component
// reloads at a DIFFERENT size. With the structural auto-defaults it is now in
// the migration set, so the bracket resets it loudly at the new size and
// updates the world stride — and the archetype neighbours survive intact
// (the old behavior left stride vs recorded size disagreeing: corruption).
//
// The reloading component is registered ONLY inside the module bracket and
// driven through the type-erased APIs: any typed World call would instantiate
// AutoComponentRegistrar<T>, whose static init pre-registers the type
// UNSTAMPED at process start. In a real module DLL that same static init runs
// during LoadLibrary INSIDE the loader bracket (stamped) — and it routes
// through RegisterComponent<T>, so the auto-defaults hook covers it too.
TEST(ComponentLayoutReloadMigratorTest, TypedOnlySizeChangeResetsInsteadOfCorrupting)
{
    World world(nullptr);
    struct TypedGrowsComp
    {
        float A = 3.0f;
        float B = 4.0f;
    };
    {
        StampScope stamp("TypedPack2", 1);
        ComponentRegistry::RegisterComponent<TypedGrowsComp>("MigratorTest::TypedGrows");
    }
    const ComponentTypeId id = GetComponentTypeId<TypedGrowsComp>();
    {
        std::vector<std::uint8_t> check;
        ASSERT_TRUE(ComponentFactory::GetDefaultBytes(id, check))
            << "typed module registration must auto-record defaults (the structural invariant)";
        ASSERT_EQ(check.size(), sizeof(TypedGrowsComp));
    }

    const EntityHandle e = world.CreateEntity();
    const float placed[2] = {7.0f, 8.0f};
    ASSERT_TRUE(world.SetComponentBytesImmediate(e, id, placed, sizeof(placed)));
    world.AddComponentImmediate(e, TypedNeighborComp{42}); // host component, auto-registered

    ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts(); // before-hook: records the 8B layout

    // "New DLL" registrars under generation 2: the typed re-registration
    // re-owns the handler, and its auto-recorded defaults land at the NEW
    // sizeof(T). The same type cannot change sizeof in-process, so the test
    // stands in for the new compile with an explicit new-size default record —
    // exactly the call RecordModuleTypedDefaults makes with the recompiled T.
    {
        StampScope stamp("TypedPack2", 2);
        ComponentRegistry::RegisterComponent<TypedGrowsComp>("MigratorTest::TypedGrows");
        const float grownDefaults[3] = {9.0f, 10.0f, 11.0f}; // grew 8B -> 12B
        ComponentFactory::RegisterDefaultBytes(id, grownDefaults, sizeof(grownDefaults),
                                               /*addable=*/false);
    }

    const std::vector<ComponentTypeId> migrated = migrator.MigrateChangedLayouts(world);
    ASSERT_EQ(migrated.size(), 1u) << "size change must be DETECTED, never silent";
    EXPECT_EQ(migrated[0], id);

    // The neighbour sharing the archetype row must be untouched by the resize.
    const auto* neighbor = world.GetComponent<TypedNeighborComp>(e);
    ASSERT_NE(neighbor, nullptr);
    EXPECT_EQ(neighbor->Sentinel, 42) << "archetype rebuild must carry neighbour columns intact";

    // The reset landed in storage: the in-test handler still reports the old
    // 8-byte sizeof (the recompiled type does not exist in this process), so a
    // capture returns the cell's first 8 bytes — which must be the NEW
    // defaults' prefix, not the placed values.
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(e, id, bytes));
    ASSERT_EQ(bytes.size(), sizeof(TypedGrowsComp));
    const float* f = reinterpret_cast<const float*>(bytes.data());
    EXPECT_FLOAT_EQ(f[0], 9.0f);
    EXPECT_FLOAT_EQ(f[1], 10.0f);

    // Idempotent: the after-hook double fire must not re-remap.
    EXPECT_TRUE(migrator.MigrateChangedLayouts(world).empty());

    // Process-global hygiene: later tests' snapshots sweep the same factory
    // map; restore the recorded defaults to the in-process handler's size so
    // the stand-in's 12B record cannot phantom-migrate in an unrelated test.
    const TypedGrowsComp inProcessDefaults{};
    ComponentFactory::RegisterDefaultBytes(id, &inProcessDefaults, sizeof(inProcessDefaults),
                                           /*addable=*/false);
}

// A reload while a SECOND live world holds the component: the across-worlds
// sweep (World::MigrateComponentLayoutAcrossWorlds via the live-world
// registry) migrates both, so no world keeps an old stride while the
// process-global handler reports the new size — the old primary-world-only
// precondition is gone, not guarded.
TEST(ComponentLayoutReloadMigratorTest, SecondLiveWorldMigratesWithTarget)
{
    World primary(nullptr);
    World second(nullptr);
    const std::string name = "MigratorTest::TwoWorlds";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 12);
    ASSERT_NE(id, 0u);
    std::vector<FieldInfo> oldFields = {FloatField("A", 0), FloatField("B", 4), FloatField("C", 8)};
    ComponentFieldRegistry::RegisterOwned(id, oldFields, name);
    const float oldDefaults[3] = {0.0f, 0.0f, 0.0f};
    ComponentFactory::RegisterDefaultBytes(id, oldDefaults, sizeof(oldDefaults), /*addable=*/false);

    const EntityHandle pe = primary.CreateEntity();
    const float pv[3] = {1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(primary.SetComponentBytesImmediate(pe, id, pv, sizeof(pv)));
    const EntityHandle se = second.CreateEntity();
    const float sv[3] = {10.0f, 20.0f, 30.0f};
    ASSERT_TRUE(second.SetComponentBytesImmediate(se, id, sv, sizeof(sv)));

    ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();

    // New build: D appended (12 -> 16), default 7.
    std::vector<FieldInfo> newFields = {FloatField("A", 0), FloatField("B", 4), FloatField("C", 8),
                                        FloatField("D", 12)};
    ComponentFieldRegistry::RegisterOwned(id, newFields, name);
    const float newDefaults[4] = {0.0f, 0.0f, 0.0f, 7.0f};
    ComponentFactory::RegisterDefaultBytes(id, newDefaults, sizeof(newDefaults), /*addable=*/false);

    ASSERT_EQ(migrator.MigrateChangedLayouts(primary).size(), 1u);

    const auto check = [&](World& w, EntityHandle e, float a, float b, float c) {
        std::vector<std::uint8_t> bytes;
        ASSERT_TRUE(w.CaptureComponentBytes(e, id, bytes));
        ASSERT_EQ(bytes.size(), 16u);
        const float* f = reinterpret_cast<const float*>(bytes.data());
        EXPECT_FLOAT_EQ(f[0], a);
        EXPECT_FLOAT_EQ(f[1], b);
        EXPECT_FLOAT_EQ(f[2], c);
        EXPECT_FLOAT_EQ(f[3], 7.0f);
    };
    check(primary, pe, 1.0f, 2.0f, 3.0f);
    // The load-bearing assertion: the world the caller did NOT pass migrated
    // in the same sweep, carrying its own values by name.
    check(second, se, 10.0f, 20.0f, 30.0f);

    EXPECT_TRUE(migrator.MigrateChangedLayouts(primary).empty()) << "double fire stays a no-op";
}

// Nothing changed across the bracket: no migration, placed bytes untouched.
// (A SAME-SIZE relayout of a field-table-less component is indistinguishable
// from this case — that blindness is exactly what field reflection removes.)
TEST(ComponentLayoutReloadMigratorTest, UnchangedLayoutUntouched)
{
    World world(nullptr);
    const std::string name = "MigratorTest::Stable";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 8);
    ASSERT_NE(id, 0u);
    const float defaults[2] = {0.0f, 0.0f};
    ComponentFactory::RegisterDefaultBytes(id, defaults, sizeof(defaults), /*addable=*/false);

    const EntityHandle e = world.CreateEntity();
    const float v[2] = {4.0f, 8.0f};
    ASSERT_TRUE(world.SetComponentBytesImmediate(e, id, v, sizeof(v)));

    ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();
    ComponentFactory::RegisterDefaultBytes(id, defaults, sizeof(defaults), /*addable=*/false);

    EXPECT_TRUE(migrator.MigrateChangedLayouts(world).empty());
    const std::vector<float> f = Floats(world, e, id, 2);
    ASSERT_EQ(f.size(), 2u);
    EXPECT_FLOAT_EQ(f[0], 4.0f);
    EXPECT_FLOAT_EQ(f[1], 8.0f);
}

namespace
{
constexpr std::string_view kRefusedModule = "RefusedLayoutPack";
constexpr std::string_view kOtherModule = "OtherLayoutPack";
// The default of every field that RegisterFloats registers: no test places it.
constexpr float kFieldDefault = -1.0f;

// Registers the component `name` with the 32-bit float fields `fields`, as the registrars of load `generation` of
// `moduleId` do: a load that is newer than the component's owner takes the component over with the new layout.
ComponentTypeId RegisterFloats(std::string_view moduleId, std::uint64_t generation, const std::string& name,
                               std::initializer_list<std::string_view> fields)
{
    const StampScope stamp(moduleId, generation);
    const std::size_t size = fields.size() * sizeof(float);
    const ComponentRegistry::ComponentInfo* existing = ComponentRegistry::GetComponentInfo(name);
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, existing ? existing->Size : size);
    const std::vector<float> defaults(fields.size(), kFieldDefault);
    ComponentRegistry::UpdateComponentLayout(id, {reinterpret_cast<const std::uint8_t*>(defaults.data()), size});

    std::vector<FieldInfo> table;
    for (const std::string_view field : fields)
        table.push_back(FloatField(field, static_cast<std::uint32_t>(table.size() * sizeof(float))));
    ComponentFieldRegistry::RegisterOwned(id, table, name);
    ComponentFactory::RegisterDefaultBytes(id, defaults.data(), size, /*addable=*/false);
    return id;
}

// Drops what load `generation` of `moduleId` registered, as the engine does when it refuses the load.
void PurgeLoad(std::string_view moduleId, std::uint64_t generation)
{
    ComponentRegistry::PurgeModuleComponents(moduleId, generation);
    ComponentFieldRegistry::PurgeModuleFieldTables(moduleId, generation);
}

// A load of `kRefusedModule` that is refused after its registrars gave `name` the fields `fields`. The editor's
// before-load hook runs, and its after-load hook does not.
void RefuseLoad(ComponentLayoutReloadMigrator& migrator, std::uint64_t generation, const std::string& name,
                std::initializer_list<std::string_view> fields)
{
    migrator.SnapshotLayouts();
    RegisterFloats(kRefusedModule, generation, name, fields);
    PurgeLoad(kRefusedModule, generation);
    ASSERT_EQ(ComponentRegistry::GetComponentInfo(name), nullptr);
}

// Gives `entity` the component `id` with `values` in its fields, in the order of its field table.
void SetFloats(World& world, EntityHandle entity, ComponentTypeId id, std::initializer_list<float> values)
{
    EXPECT_TRUE(world.SetComponentBytesImmediate(entity, id, values.begin(), values.size() * sizeof(float)));
}

// A new entity with the component `id` that holds `values`.
EntityHandle PlaceFloats(World& world, ComponentTypeId id, std::initializer_list<float> values)
{
    const EntityHandle entity = world.CreateEntity();
    SetFloats(world, entity, id, values);
    return entity;
}

// The field `name` of the component `id` of `entity`, read through the registered field table.
float FieldOf(const World& world, EntityHandle entity, ComponentTypeId id, std::string_view name)
{
    const FieldInfo* field = ComponentFieldRegistry::FindField(id, name);
    EXPECT_NE(field, nullptr) << name;
    if (!field)
        return 0.0f;
    const std::vector<float> values = Floats(world, entity, id, field->Offset / sizeof(float) + 1);
    EXPECT_FALSE(values.empty()) << name << " is outside the component";
    return values.empty() ? 0.0f : values.back();
}
} // namespace

// The load after a refused one migrates placed components from the layout they had before the refused load.
TEST(ComponentLayoutReloadMigratorTest, ALoadAfterARefusedLoadCarriesThePlacedValues)
{
    World world(nullptr);
    const std::string name = "MigratorTest::RefusedOnce";
    const ComponentTypeId id = RegisterFloats(kRefusedModule, 1, name, {"A", "B"});
    const EntityHandle first = PlaceFloats(world, id, {1.0f, 2.0f});
    const EntityHandle second = PlaceFloats(world, id, {3.0f, 4.0f});
    ComponentLayoutReloadMigrator migrator;

    RefuseLoad(migrator, 2, name, {"B", "X", "A"});
    migrator.SnapshotLayouts();
    ASSERT_EQ(RegisterFloats(kRefusedModule, 3, name, {"C", "B", "A"}), id);

    EXPECT_EQ(migrator.MigrateChangedLayouts(world), std::vector<ComponentTypeId>{id});
    EXPECT_FLOAT_EQ(FieldOf(world, first, id, "A"), 1.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, first, id, "B"), 2.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, first, id, "C"), kFieldDefault);
    EXPECT_FLOAT_EQ(FieldOf(world, second, id, "A"), 3.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, second, id, "B"), 4.0f);
}

// Two refused loads give the component two other layouts. The good load migrates from the layout before both.
TEST(ComponentLayoutReloadMigratorTest, ALoadAfterTwoRefusedLoadsMigratesFromTheLayoutBeforeBoth)
{
    World world(nullptr);
    const std::string name = "MigratorTest::RefusedTwice";
    const ComponentTypeId id = RegisterFloats(kRefusedModule, 1, name, {"A", "B"});
    const EntityHandle entity = PlaceFloats(world, id, {1.0f, 2.0f});
    ComponentLayoutReloadMigrator migrator;

    RefuseLoad(migrator, 2, name, {"B", "X", "A"});
    RefuseLoad(migrator, 3, name, {"X", "Y", "B", "A"});
    migrator.SnapshotLayouts();
    ASSERT_EQ(RegisterFloats(kRefusedModule, 4, name, {"B", "A"}), id);

    EXPECT_EQ(migrator.MigrateChangedLayouts(world), std::vector<ComponentTypeId>{id});
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "A"), 1.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "B"), 2.0f);
}

// A load that gives the component back the layout it had before the refused load migrates nothing. The bracket is
// then closed: the next changed load migrates from that layout.
TEST(ComponentLayoutReloadMigratorTest, ALoadOfTheSameLayoutAfterARefusedLoadMigratesNothing)
{
    World world(nullptr);
    const std::string name = "MigratorTest::RefusedSame";
    const ComponentTypeId id = RegisterFloats(kRefusedModule, 1, name, {"A", "B"});
    const EntityHandle entity = PlaceFloats(world, id, {1.0f, 2.0f});
    ComponentLayoutReloadMigrator migrator;

    RefuseLoad(migrator, 2, name, {"B", "X", "A"});
    migrator.SnapshotLayouts();
    ASSERT_EQ(RegisterFloats(kRefusedModule, 3, name, {"A", "B"}), id);
    EXPECT_TRUE(migrator.MigrateChangedLayouts(world).empty());
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "A"), 1.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "B"), 2.0f);

    migrator.SnapshotLayouts();
    RegisterFloats(kRefusedModule, 4, name, {"B", "A"});
    EXPECT_EQ(migrator.MigrateChangedLayouts(world), std::vector<ComponentTypeId>{id});
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "A"), 1.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "B"), 2.0f);
}

// While one module is refused, the loads of another module migrate only that module's components: default bytes of
// the refused build that are still in ComponentFactory are no layout to migrate to.
TEST(ComponentLayoutReloadMigratorTest, TheLoadsOfAnotherModuleLeaveTheComponentsOfARefusedModuleAlone)
{
    World world(nullptr);
    const std::string name = "MigratorTest::RefusedNeighbor";
    const std::string otherName = "MigratorTest::LoadedNeighbor";
    const ComponentTypeId id = RegisterFloats(kRefusedModule, 1, name, {"A", "B"});
    const ComponentTypeId other = RegisterFloats(kOtherModule, 1, otherName, {"P", "Q"});
    const EntityHandle entity = PlaceFloats(world, id, {1.0f, 2.0f});
    SetFloats(world, entity, other, {5.0f, 6.0f});
    ComponentLayoutReloadMigrator migrator;

    RefuseLoad(migrator, 2, name, {"B", "X", "A"});
    // A cached load of the other module runs only the after-load hook.
    EXPECT_TRUE(migrator.MigrateChangedLayouts(world).empty());
    migrator.SnapshotLayouts();
    RegisterFloats(kOtherModule, 2, otherName, {"Q", "P"});
    EXPECT_EQ(migrator.MigrateChangedLayouts(world), std::vector<ComponentTypeId>{other});

    migrator.SnapshotLayouts();
    ASSERT_EQ(RegisterFloats(kRefusedModule, 3, name, {"C", "B", "A"}), id);
    EXPECT_EQ(migrator.MigrateChangedLayouts(world), std::vector<ComponentTypeId>{id});
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "A"), 1.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "B"), 2.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, other, "P"), 5.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, other, "Q"), 6.0f);
}

// The first good build after a refused one no longer has the component, and a later build has it again: its placed
// values wait for that build.
TEST(ComponentLayoutReloadMigratorTest, AComponentThatComesBackInALaterLoadCarriesThePlacedValues)
{
    World world(nullptr);
    const std::string name = "MigratorTest::RefusedAndGone";
    const std::string keptName = "MigratorTest::KeptByEachBuild";
    const ComponentTypeId id = RegisterFloats(kRefusedModule, 1, name, {"A", "B"});
    RegisterFloats(kRefusedModule, 1, keptName, {"K"});
    const EntityHandle entity = PlaceFloats(world, id, {1.0f, 2.0f});
    ComponentLayoutReloadMigrator migrator;

    RefuseLoad(migrator, 2, name, {"B", "X", "A"});
    migrator.SnapshotLayouts();
    RegisterFloats(kRefusedModule, 3, keptName, {"K"});
    EXPECT_TRUE(migrator.MigrateChangedLayouts(world).empty());

    migrator.SnapshotLayouts();
    ASSERT_EQ(RegisterFloats(kRefusedModule, 4, name, {"C", "B", "A"}), id);
    EXPECT_EQ(migrator.MigrateChangedLayouts(world), std::vector<ComponentTypeId>{id});
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "A"), 1.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "B"), 2.0f);
}

namespace
{
// A script reload that gives the C# component `name` the float fields `fields`. The C# registration migrates the
// placed components itself.
void ReloadManagedFloats(World& world, std::uint64_t generation, const std::string& name,
                         std::initializer_list<std::string_view> fields)
{
    const ComponentTypeId id = ComponentRegistry::GetComponentTypeId(name);
    std::vector<std::string> oldNames;
    const std::span<const FieldInfo> registered = ComponentFieldRegistry::Get(id);
    std::vector<FieldInfo> oldFields(registered.begin(), registered.end());
    oldNames.reserve(oldFields.size());
    for (FieldInfo& field : oldFields)
        field.Name = oldNames.emplace_back(field.Name);
    const std::size_t oldSize = ComponentRegistry::GetHandler(id)->GetComponentSize();

    RegisterFloats(kManagedModuleId, generation, name, fields);
    const std::span<const FieldInfo> current = ComponentFieldRegistry::Get(id);
    std::vector<std::uint8_t> defaults;
    ASSERT_TRUE(ComponentFactory::GetDefaultBytes(id, defaults));
    World::MigrateComponentLayoutAcrossWorlds(
        world, ComponentLayoutChange{id, std::move(oldFields), oldSize,
                                     std::vector<FieldInfo>(current.begin(), current.end()), defaults.size(), defaults});
}
} // namespace

// A script reload between a refused load and the good one: the C# component migrates once, by its own registration,
// and the native component migrates at the good load.
TEST(ComponentLayoutReloadMigratorTest, AScriptReloadBesideARefusedLoadMigratesItsComponentOnce)
{
    World world(nullptr);
    const std::string name = "MigratorTest::RefusedBesideManaged";
    const std::string managedName = "MigratorTest::Managed";
    const ComponentTypeId id = RegisterFloats(kRefusedModule, 1, name, {"A", "B"});
    const ComponentTypeId managed = RegisterFloats(kManagedModuleId, 1, managedName, {"P", "Q"});
    const EntityHandle entity = PlaceFloats(world, id, {1.0f, 2.0f});
    SetFloats(world, entity, managed, {5.0f, 6.0f});
    ComponentLayoutReloadMigrator migrator;

    RefuseLoad(migrator, 2, name, {"B", "X", "A"});
    ReloadManagedFloats(world, 2, managedName, {"Q", "R", "P"});
    migrator.SnapshotLayouts();
    ASSERT_EQ(RegisterFloats(kRefusedModule, 3, name, {"C", "B", "A"}), id);
    EXPECT_EQ(migrator.MigrateChangedLayouts(world), std::vector<ComponentTypeId>{id});
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "A"), 1.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, id, "B"), 2.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, managed, "P"), 5.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, managed, "Q"), 6.0f);
}

// An after-load hook that runs again with no before-load hook. A layout that the last load did not change is no longer
// in the snapshot, so a C# component that a script reload changed since does not migrate again.
TEST(ComponentLayoutReloadMigratorTest, ARepeatedAfterHookDoesNotMigrateAReloadedScriptComponentAgain)
{
    World world(nullptr);
    const std::string managedName = "MigratorTest::ManagedAfterLoad";
    const ComponentTypeId managed = RegisterFloats(kManagedModuleId, 1, managedName, {"P", "Q"});
    const EntityHandle entity = PlaceFloats(world, managed, {5.0f, 6.0f});
    ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();
    ASSERT_TRUE(migrator.MigrateChangedLayouts(world).empty());

    ReloadManagedFloats(world, 2, managedName, {"Q", "P"});
    EXPECT_TRUE(migrator.MigrateChangedLayouts(world).empty());
    EXPECT_FLOAT_EQ(FieldOf(world, entity, managed, "P"), 5.0f);
    EXPECT_FLOAT_EQ(FieldOf(world, entity, managed, "Q"), 6.0f);
}

// The text of an enumerator and the table of a struct go with the module that registered them. The copy of a field
// table keeps its own, also after it moves.
TEST(ComponentLayoutReloadMigratorTest, AnOwnedFieldTableOutlivesTheModuleThatRegisteredIt)
{
    const std::string structName = "MigratorTest::OwnedSlot";
    const ComponentTypeId slot = ComponentRegistry::RegisterBlobComponent(structName, 8);
    // The size of an element is the size of the default bytes of its struct.
    const std::vector<std::uint8_t> slotDefaults(8);
    ComponentFactory::RegisterDefaultBytes(slot, slotDefaults.data(), slotDefaults.size(), false);
    ComponentFieldRegistry::RegisterOwned(slot, std::vector<FieldInfo>{FloatField("Ammo", 0), FloatField("Kind", 4)},
                                          structName);
    // Storage that the test overwrites below, as an unload does with the constants of a module.
    std::string calm = "Calm";
    std::vector<EnumNameValue> moods{{calm, 3}};
    FieldInfo mood{"Mood", 0, 4u, FieldTypeId::Int32};
    mood.EnumNames = moods;
    FieldInfo slots{"Slots", 4, 16u, FieldTypeId::Unknown};
    slots.ElementStruct = slot;
    const std::string name = "MigratorTest::OwnedHolder";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 20);
    ComponentFieldRegistry::RegisterOwned(id, std::vector<FieldInfo>{mood, slots}, name);

    std::vector<OwnedFieldTable> tables;
    tables.emplace_back(id);
    calm = "????";
    moods.front() = {"", 0};
    ComponentFieldRegistry::UnregisterForTests(id);
    ComponentFieldRegistry::UnregisterForTests(slot);
    const OwnedFieldTable table = std::move(tables.front());
    tables.clear();

    ASSERT_EQ(table.Fields.size(), 2u);
    EXPECT_EQ(table.Fields[0].Name, "Mood");
    ASSERT_EQ(table.Fields[0].EnumNames.size(), 1u);
    EXPECT_EQ(table.Fields[0].EnumNames[0].Name, "Calm");
    EXPECT_EQ(table.Fields[0].EnumNames[0].Value, 3);
    ASSERT_EQ(table.Structs.size(), 1u);
    EXPECT_EQ(table.Structs[0].Struct, slot);
    EXPECT_EQ(table.Structs[0].Stride, 8u);
    ASSERT_EQ(table.Structs[0].Fields.size(), 2u);
    EXPECT_EQ(table.Structs[0].Fields[0].Name, "Ammo");
    EXPECT_EQ(table.Structs[0].Fields[1].Name, "Kind");
}
