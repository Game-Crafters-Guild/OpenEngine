#include <gtest/gtest.h>

#include "DebugServer/Components/SchemaComponentApply.h"

#include "Components/Rendering/AmbientLight.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ScopedGameModule.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "TerrainGrass/Scene/TerrainGrassSceneSchemas.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using json = nlohmann::json;

constexpr const char* kHeightmapGuid = "f49ad153-cf5c-44e0-9540-e6a8712871fb";
// The known value of stored padding bytes. A write that changes no field keeps it.
constexpr uint8_t kPaddingFill = 0xA5;

std::string ApplyTerrain(ECS::World& world, ECS::EntityHandle entity, const json& values)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    EXPECT_NE(schema, nullptr);
    return Editor::ApplyComponentViaSchema(world, entity, "Terrain", *schema, values);
}

// set_component renders a JSON string as raw schema text, so the heightmap GUID reaches the schema
// as a bare token. It must bind the heightmap the way the quoted scene-file form does: it used to be
// refused ("terrainAsset must be a GUID string"), so a terrain could not be pointed at its heightmap
// over the debug port at all.
TEST(SchemaComponentApplyTests, TerrainHeightmapBindsFromABareGuid)
{
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Components::Terrain{});

    const std::string refusal = ApplyTerrain(world, e, {{"baseSource", 1}, {"terrainAsset", kHeightmapGuid}});

    EXPECT_TRUE(refusal.empty()) << refusal;
    const auto* terrain = world.GetComponent<Components::Terrain>(e);
    ASSERT_NE(terrain, nullptr);
    EXPECT_EQ(terrain->BaseSource, Components::TerrainBaseSource::HeightmapAsset);
    EXPECT_EQ(terrain->TerrainAssetGuid.ToGuid(), GUID(kHeightmapGuid));
}

// The schema applies one key at a time, in the object's (alphabetical) key order. A refused key
// must not leave the keys before it applied: baseSource landing without its heightmap switched a
// noise terrain to a flat one and reported an error, so the terrain changed on a refused request.
TEST(SchemaComponentApplyTests, ARefusedKeyLeavesTheComponentAsItWas)
{
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    Components::Terrain authored{};
    authored.SizeX = 640.0f;
    world.AddComponentImmediate(e, authored);

    const std::string refusal =
        ApplyTerrain(world, e, {{"baseSource", 1}, {"sizeX", 2048.0f}, {"terrainAsset", "not-a-guid"}});

    EXPECT_FALSE(refusal.empty());
    const auto* terrain = world.GetComponent<Components::Terrain>(e);
    ASSERT_NE(terrain, nullptr);
    EXPECT_EQ(terrain->BaseSource, Components::TerrainBaseSource::Flat);
    EXPECT_FLOAT_EQ(terrain->SizeX, 640.0f);
    EXPECT_TRUE(terrain->TerrainAssetGuid.IsNull());
}

// get_entity_components reports an unbound reference as "", and its output is meant to be written
// back as it is. The empty string must clear the reference, not be refused as an empty value.
TEST(SchemaComponentApplyTests, AnEmptyStringClearsTheHeightmap)
{
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    Components::Terrain bound{};
    bound.TerrainAssetGuid.Set(GUID(kHeightmapGuid));
    world.AddComponentImmediate(e, bound);

    const std::string refusal = ApplyTerrain(world, e, {{"terrainAsset", ""}});

    EXPECT_TRUE(refusal.empty()) << refusal;
    const auto* terrain = world.GetComponent<Components::Terrain>(e);
    ASSERT_NE(terrain, nullptr);
    EXPECT_TRUE(terrain->TerrainAssetGuid.IsNull());
}

// A Terrain key may write another component (the grass keys write TerrainGrass). A refused request
// leaves that one as it was too, so a client retrying after the refusal does not apply it twice.
TEST(SchemaComponentApplyTests, ARefusedKeyLeavesTheComponentsOtherKeysWroteAsTheyWere)
{
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Components::Terrain{});

    const std::string refusal = ApplyTerrain(world, e, {{"grassBladeHeight", 7.5f}, {"terrainAsset", "not-a-guid"}});

    EXPECT_FALSE(refusal.empty());
    EXPECT_EQ(world.GetComponent<Components::TerrainGrass>(e), nullptr)
        << "the refused request left a TerrainGrass it added";
}

// A key the component has no field for is refused with the one unknown-field message, and the key
// before it does not land: on an entity with the component its value stays, and on an entity
// without it nothing is left behind.
TEST(SchemaComponentApplyTests, AnUnknownKeyIsRefusedWithTheOneMessageAndTheKnownKeyBeforeItDoesNotLand)
{
    const std::string expected = "Terrain.nosuchfield: " + Scene::UnknownFieldMessage("Terrain", "nosuchfield");

    ECS::World world;
    const ECS::EntityHandle withTerrain = world.CreateEntity();
    world.AddComponentImmediate(withTerrain, Components::Terrain{});
    EXPECT_EQ(ApplyTerrain(world, withTerrain, {{"castShadows", false}, {"nosuchfield", 1}}), expected);
    const auto* terrain = world.GetComponent<Components::Terrain>(withTerrain);
    ASSERT_NE(terrain, nullptr);
    EXPECT_TRUE(terrain->CastShadows);

    const ECS::EntityHandle bare = world.CreateEntity();
    EXPECT_EQ(ApplyTerrain(world, bare, {{"castShadows", false}, {"nosuchfield", 1}}), expected);
    EXPECT_EQ(world.GetComponent<Components::Terrain>(bare), nullptr)
        << "the refused request left a Terrain it added";
}

// The TerrainGrass schema refuses a misspelled key the same way: the request names the key with the
// one unknown-field message, and the key before it does not land.
TEST(SchemaComponentApplyTests, AMisspelledTerrainGrassKeyIsRefusedWithTheOneMessage)
{
    Scene::EnsureTerrainGrassSceneSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("TerrainGrass");
    ASSERT_NE(schema, nullptr);

    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Components::TerrainGrass{});
    const std::string refusal = Editor::ApplyComponentViaSchema(world, e, "TerrainGrass", *schema,
                                                                {{"bladeHeight", 2.0f}, {"bladewidht", 0.01f}});
    EXPECT_EQ(refusal, "TerrainGrass.bladewidht: " + Scene::UnknownFieldMessage("TerrainGrass", "bladewidht"));
    const auto* grass = world.GetComponent<Components::TerrainGrass>(e);
    ASSERT_NE(grass, nullptr);
    EXPECT_FLOAT_EQ(grass->BladeHeight, Components::TerrainGrass{}.BladeHeight);
}

// set_component with no values adds the component's defaults. A type that the ECS cannot hold (an
// element struct, which lives only in its owner's table) is refused, never answered `ok`.
TEST(SchemaComponentApplyTests, AnAddOfAComponentThatCannotBeCreatedIsRefused)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("SplinePavingMember");
    ASSERT_NE(schema, nullptr);
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();

    const std::string refusal =
        Editor::ApplyComponentViaSchema(world, e, "SplinePavingMember", *schema, json::object());

    EXPECT_NE(refusal.find("cannot create component"), std::string::npos) << refusal;
    EXPECT_FALSE(world.HasComponent(e, ECS::ComponentFieldRegistry::FindByName("SplinePavingMember")));
}

// get_entity_components prints a component through its schema, and the print written back changes
// nothing. Terrain is the second schema the reader serves.
TEST(SchemaComponentApplyTests, ATerrainReadWrittenBackChangesNothing)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    ASSERT_NE(schema, nullptr);
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    Components::Terrain authored{};
    authored.SizeX = 640.0f;
    authored.HeightScale = 0.1f;
    authored.CastShadows = false;
    world.AddComponentImmediate(e, authored);
    std::vector<uint8_t> before;
    world.CaptureComponentBytes(e, ECS::GetComponentTypeId<Components::Terrain>(), before);

    const json read = Editor::ReadComponentViaSchema(world, e, *schema);
    const std::string refusal = Editor::ApplyComponentViaSchema(world, e, "Terrain", *schema, read);

    EXPECT_TRUE(refusal.empty()) << refusal;
    std::vector<uint8_t> after;
    world.CaptureComponentBytes(e, ECS::GetComponentTypeId<Components::Terrain>(), after);
    EXPECT_EQ(after, before);
    EXPECT_EQ(Editor::ReadComponentViaSchema(world, e, *schema), read);
}

// AmbientLight has tail padding. The authored component is built in bytes set to a known value, so
// its stored padding is known and a write that changes no field must keep it.
TEST(SchemaComponentApplyTests, AnAmbientLightReadWrittenBackKeepsItsStoredPadding)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("AmbientLight");
    ASSERT_NE(schema, nullptr);
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    alignas(Components::AmbientLight) std::byte storage[sizeof(Components::AmbientLight)];
    std::memset(storage, kPaddingFill, sizeof(storage));
    auto* authored = new (storage) Components::AmbientLight;
    authored->Intensity = 40.0f;
    authored->AffectSpecular = true;
    world.AddComponentImmediate(e, *authored);
    std::vector<uint8_t> before;
    world.CaptureComponentBytes(e, ECS::GetComponentTypeId<Components::AmbientLight>(), before);

    const json read = Editor::ReadComponentViaSchema(world, e, *schema);
    const std::string refusal = Editor::ApplyComponentViaSchema(world, e, "AmbientLight", *schema, read);

    EXPECT_TRUE(refusal.empty()) << refusal;
    std::vector<uint8_t> after;
    world.CaptureComponentBytes(e, ECS::GetComponentTypeId<Components::AmbientLight>(), after);
    EXPECT_EQ(after, before);
}

// Tail padding is shorter than the type's alignment, and no component is aligned to more than 16 bytes. A longer run
// after the last reflected field is not padding.
constexpr std::size_t kTailBytes = 15;

std::vector<std::string> SavedSchemaLines(const ECS::World& world, ECS::EntityHandle entity,
                                          const Scene::ISceneComponentSchema& schema)
{
    std::vector<std::string> lines;
    schema.Serialize(world, entity, Scene::SceneWriteContext::WithoutWorld(), lines);
    return lines;
}

// The tail padding of a reflected type: the bytes after the end of its last field. The scanner reflects a struct
// only when it sees every field, so no field lies there. Empty, with `reason` set, when the walk cannot know.
std::vector<std::size_t> TailPaddingBytes(ECS::ComponentTypeId typeId, std::size_t size, std::string& reason)
{
    const std::span<const ECS::FieldInfo> fields = ECS::ComponentFieldRegistry::Get(typeId);
    if (fields.empty())
    {
        reason = "not reflected, so its tail can hold unsaved runtime fields, size " + std::to_string(size);
        return {};
    }
    std::size_t fieldsEnd = 0;
    for (const ECS::FieldInfo& field : fields)
        fieldsEnd = std::max<std::size_t>(fieldsEnd, field.Offset + field.Size);
    if (fieldsEnd >= size)
    {
        reason = "no tail padding, size " + std::to_string(size);
        return {};
    }
    if (size - fieldsEnd > kTailBytes)
    {
        reason = std::to_string(size - fieldsEnd) + " bytes after the last reflected field, more than padding";
        return {};
    }
    std::vector<std::size_t> padding;
    for (std::size_t i = fieldsEnd; i < size; ++i)
        padding.push_back(i);
    return padding;
}

// The bytes that differ, except the `ignored` ones; a size change when the component was removed or replaced.
std::string ByteDifference(const std::vector<uint8_t>& after, const std::vector<uint8_t>& stored,
                           const std::vector<std::size_t>& ignored)
{
    if (after.size() != stored.size())
        return " size " + std::to_string(after.size()) + " for " + std::to_string(stored.size());
    std::string out;
    for (std::size_t i = 0; i < stored.size(); ++i)
    {
        if (after[i] != stored[i] && std::find(ignored.begin(), ignored.end(), i) == ignored.end())
            out += " [" + std::to_string(i) + "] " + std::to_string(after[i]) + " for " + std::to_string(stored[i]);
    }
    return out;
}

// The schema's apply of the lines `source` saves, onto `target`: keys in lowercase, values as saved, as the
// scene loader hands them over. It proves the schema's apply, not the loader. Empty when the schema takes
// every line, else the refused key and the reason.
std::string ApplySavedLinesThroughTheSchema(ECS::World& world, ECS::EntityHandle source, ECS::EntityHandle target,
                                            const Scene::ISceneComponentSchema& schema)
{
    std::vector<std::string> lines;
    schema.Serialize(world, source, Scene::SceneWriteContext::WithoutWorld(), lines);
    const std::string prefix = std::string(schema.GetComponentName()) + ".";
    std::vector<std::pair<std::string, std::string>> owned;
    for (const std::string& line : lines)
    {
        const std::size_t equals = line.find(" = ");
        if (!line.starts_with(prefix) || equals == std::string::npos)
            continue;
        owned.emplace_back(ToLowerAscii(line.substr(prefix.size(), equals - prefix.size())), line.substr(equals + 3));
    }
    std::vector<std::pair<std::string_view, std::string_view>> props(owned.begin(), owned.end());
    std::string error;
    std::size_t failedIndex = 0;
    if (!schema.ApplyProperties(world, target, Scene::SceneReadContext{}, props, &error, &failedIndex))
        return owned[failedIndex].first + ": " + error;
    return {};
}

// Stores `stored`, writes the schema's saved lines back through the Editor's set_component path and through the
// scene load's ApplyProperties, and says where the bytes differ from `stored` after each, except the `ignored` ones.
// Empty when both keep them.
std::string ReadWrittenBackDifference(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                                      const Scene::ISceneComponentSchema& schema, const std::vector<uint8_t>& stored,
                                      const std::vector<std::size_t>& ignored)
{
    const std::string name(schema.GetComponentName());
    std::string difference;
    std::vector<uint8_t> after;

    world.SetComponentBytesImmediate(entity, typeId, stored.data(), stored.size());
    const json read = Editor::ReadComponentViaSchema(world, entity, schema);
    const std::string refusal = Editor::ApplyComponentViaSchema(world, entity, name, schema, read);
    world.CaptureComponentBytes(entity, typeId, after);
    if (!refusal.empty())
        difference += " set_component refused: " + refusal + ";";
    else if (const std::string bytes = ByteDifference(after, stored, ignored); !bytes.empty())
        difference += " set_component:" + bytes + ";";

    world.SetComponentBytesImmediate(entity, typeId, stored.data(), stored.size());
    const std::string loadRefusal = ApplySavedLinesThroughTheSchema(world, entity, entity, schema);
    world.CaptureComponentBytes(entity, typeId, after);
    if (!loadRefusal.empty())
        difference += " load refused " + loadRefusal + ";";
    else if (const std::string bytes = ByteDifference(after, stored, ignored); !bytes.empty())
        difference += " load:" + bytes + ";";
    return difference;
}

// Every hand-written schema registered here: a stored component whose tail padding holds kPaddingFill, written back
// from its own saved lines, keeps every byte, so the Editor's byte compare sees no change. The test's XML records
// each schema the walk holds and each it cannot hold, with the reason.
TEST(SchemaComponentApplyTests, EverySchemaReadWrittenBackKeepsTheStoredTailBytes)
{
    Scene::EnsureBuiltInSchemasRegistered();
    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();
    std::vector<std::string> held;
    std::vector<std::string> notHeld;
    for (const Scene::ISceneComponentSchema* schema : Scene::SceneSchemaRegistry::GetAllSorted())
    {
        const std::string name(schema->GetComponentName());
        const ECS::ComponentTypeId typeId = schema->GetOwnedComponentType();
        const ECS::ComponentRegistry::ComponentInfo* info =
            typeId != 0 ? ECS::ComponentRegistry::GetComponentInfo(typeId) : nullptr;
        if (info == nullptr)
        {
            notHeld.push_back(name + ": no registered component type");
            continue;
        }
        ECS::World world;
        const ECS::EntityHandle entity = world.CreateEntity();
        std::string error;
        std::vector<uint8_t> base;
        const bool fromDefault =
            schema->AddDefault(world, entity, &error) && world.CaptureComponentBytes(entity, typeId, base);
        if (!fromDefault)
            base.assign(info->Size, 0);
        world.SetComponentBytesImmediate(entity, typeId, base.data(), base.size());
        if (SavedSchemaLines(world, entity, *schema).empty())
        {
            notHeld.push_back(name + ": saves no line");
            continue;
        }
        std::string reason;
        const std::vector<std::size_t> tail = TailPaddingBytes(typeId, info->Size, reason);
        if (tail.empty())
        {
            notHeld.push_back(name + ": " + reason);
            continue;
        }
        std::vector<uint8_t> stored = base;
        for (const std::size_t i : tail)
            stored[i] = kPaddingFill;
        // A change outside the padding is a defect of its own; the padding is not judged then.
        const std::string fieldChange = ReadWrittenBackDifference(world, entity, typeId, *schema, stored, tail);
        if (!fieldChange.empty())
        {
            notHeld.push_back(name + ": changes outside the tail padding:" + fieldChange);
            continue;
        }
        EXPECT_EQ(ReadWrittenBackDifference(world, entity, typeId, *schema, stored, {}), "") << name;
        held.push_back(name + " size " + std::to_string(info->Size) + ", tail bytes from " +
                       std::to_string(tail.front()) + ", " + std::to_string(tail.size()) + " filled" +
                       (fromDefault ? "" : ", zero base"));
    }
    RecordProperty("held", Join(held, "; "));
    RecordProperty("not_held", Join(notHeld, "; "));
    for (const std::string_view expected : {"AmbientLight", "Skybox", "Terrain"})
    {
        const bool found = std::any_of(held.begin(), held.end(), [&](const std::string& line)
                                       { return line.starts_with(std::string(expected) + " size"); });
        EXPECT_TRUE(found) << expected << " is not held";
    }
}

// How many bytes of a component differ between two captures; the size when the sizes differ.
std::size_t DifferingBytes(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    if (a.size() != b.size())
        return std::max(a.size(), b.size());
    std::size_t count = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        count += a[i] != b[i] ? 1 : 0;
    return count;
}

// Writes the read of `e` back through set_component and its saved lines through the schema's apply onto a new entity.
// Both must take every value and read back the same. The bytes set_component changed go to the test's XML.
void ExpectTheReadWrittenBackKeepsEveryValue(ECS::World& world, ECS::EntityHandle e, ECS::ComponentTypeId typeId,
                                             const Scene::ISceneComponentSchema& schema)
{
    const std::string name(schema.GetComponentName());
    const json read = Editor::ReadComponentViaSchema(world, e, schema);
    std::vector<uint8_t> before;
    world.CaptureComponentBytes(e, typeId, before);

    const std::string refusal = Editor::ApplyComponentViaSchema(world, e, name, schema, read);
    EXPECT_TRUE(refusal.empty()) << "set_component: " << refusal;
    EXPECT_EQ(Editor::ReadComponentViaSchema(world, e, schema), read) << "set_component";
    std::vector<uint8_t> after;
    world.CaptureComponentBytes(e, typeId, after);
    testing::Test::RecordProperty("set_component_bytes_changed", static_cast<int>(DifferingBytes(before, after)));

    const ECS::EntityHandle loaded = world.CreateEntity();
    const std::string applyRefusal = ApplySavedLinesThroughTheSchema(world, e, loaded, schema);
    EXPECT_TRUE(applyRefusal.empty()) << "schema apply: " << applyRefusal;
    EXPECT_EQ(Editor::ReadComponentViaSchema(world, loaded, schema), read) << "schema apply";
}

// A sky's day-curve Bezier is saved as six numbers with commas. The Editor reads it as that text, and
// set_component and the schema's apply of the saved lines take it back with every control point.
TEST(SchemaComponentApplyTests, ASkyReadWrittenBackKeepsItsBezierCurves)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("SkyEnvironment");
    ASSERT_NE(schema, nullptr);
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    Components::SkyEnvironment authored{};
    authored.BelowHorizonBlendSharpnessBezier = {0.3f, 1.5f, 0.6f, 2.0f, 2.5f, 3.0f};
    world.AddComponentImmediate(e, authored);

    EXPECT_TRUE(Editor::ReadComponentViaSchema(world, e, *schema)["BelowHorizonBlendSharpnessBezier"].is_string());
    ExpectTheReadWrittenBackKeepsEveryValue(world, e, ECS::GetComponentTypeId<Components::SkyEnvironment>(), *schema);
    const auto* written = world.GetComponent<Components::SkyEnvironment>(e);
    ASSERT_NE(written, nullptr);
    EXPECT_EQ(written->BelowHorizonBlendSharpnessBezier.Control2Y, 2.0f);
    EXPECT_EQ(written->BelowHorizonBlendSharpnessBezier.AnchorEndY, 3.0f);
}

// A camera's exposure compensation curve is saved as keys of six numbers. The Editor reads it as that text,
// and a set_component of the read keeps both keys.
TEST(SchemaComponentApplyTests, ACameraReadWrittenBackKeepsItsExposureCompensationCurve)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Camera");
    ASSERT_NE(schema, nullptr);
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    Components::Camera authored{};
    ASSERT_EQ(authored.AutoExposureCompensationCurve.KeyCount, 2);
    authored.AutoExposureCompensationCurve.Keys[1].Value = 0.75f;
    world.AddComponentImmediate(e, authored);

    EXPECT_TRUE(Editor::ReadComponentViaSchema(world, e, *schema)["autoExposureCompensationCurve"].is_string());
    ExpectTheReadWrittenBackKeepsEveryValue(world, e, ECS::GetComponentTypeId<Components::Camera>(), *schema);
    const auto* written = world.GetComponent<Components::Camera>(e);
    ASSERT_NE(written, nullptr);
    ASSERT_EQ(written->AutoExposureCompensationCurve.KeyCount, 2);
    EXPECT_EQ(written->AutoExposureCompensationCurve.Keys[1].Value, 0.75f);
}

// A Disabled tag applied to an entity that has the tag changes no byte of its storage, through the schema's apply
// of its saved lines and through set_component, so the Editor's byte compare records no undo step for it.
TEST(SchemaComponentApplyTests, ADisabledTagAppliedAgainKeepsItsByte)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Disabled");
    ASSERT_NE(schema, nullptr);
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, ECS::Disabled{});
    for (const uint8_t marker : {uint8_t{0xA5}, uint8_t{0x5A}})
    {
        for (const bool viaSetComponent : {false, true})
        {
            const char* const leg = viaSetComponent ? "set_component" : "schema apply";
            auto* tag = world.GetComponentForWrite<ECS::Disabled>(e);
            ASSERT_NE(tag, nullptr);
            std::memcpy(tag, &marker, sizeof(marker));
            const std::string refusal = viaSetComponent
                ? Editor::ApplyComponentViaSchema(world, e, "Disabled", *schema, Editor::ReadComponentViaSchema(world, e, *schema))
                : ApplySavedLinesThroughTheSchema(world, e, e, *schema);
            EXPECT_EQ(refusal, "") << leg;
            std::vector<uint8_t> bytes;
            ASSERT_TRUE(world.CaptureComponentBytes(e, ECS::GetComponentTypeId<ECS::Disabled>(), bytes));
            ASSERT_EQ(bytes.size(), 1u);
            EXPECT_EQ(bytes[0], marker) << leg;
        }
    }
}

// Non-finite floats stay strings in JSON (JSON has no NaN or infinity) and -0 stays a signed float,
// so a component read over the debug port survives JSON serialization and writes back unchanged.
TEST(SchemaComponentApplyTests, NonFiniteAndNegativeZeroValuesRoundTripThroughJsonWire)
{
    Scene::EnsureBuiltInSchemasRegistered();
    Scene::EnsureTerrainSceneSchemasRegistered();

    const Scene::ISceneComponentSchema* noiseSchema = Scene::SceneSchemaRegistry::Find("TerrainNoiseEffect");
    ASSERT_NE(noiseSchema, nullptr);
    ECS::World world;
    const ECS::EntityHandle source = world.CreateEntity();
    Components::TerrainNoiseEffect authored{};
    authored.Amplitude = std::numeric_limits<float>::quiet_NaN();
    authored.FeatureSize = std::numeric_limits<float>::infinity();
    authored.Lacunarity = -std::numeric_limits<float>::infinity();
    authored.Persistence = -0.0f;
    world.AddComponentImmediate(source, authored);

    const json read = Editor::ReadComponentViaSchema(world, source, *noiseSchema);
    EXPECT_TRUE(read["amplitude"].is_string()) << read.dump();
    EXPECT_TRUE(read["featureSize"].is_string()) << read.dump();
    EXPECT_TRUE(read["lacunarity"].is_string()) << read.dump();
    EXPECT_TRUE(read["persistence"].is_number_float()) << read.dump();

    const json wire = json::parse(read.dump());
    const ECS::EntityHandle target = world.CreateEntity();
    const std::string refusal =
        Editor::ApplyComponentViaSchema(world, target, "TerrainNoiseEffect", *noiseSchema, wire);
    EXPECT_TRUE(refusal.empty()) << refusal;

    const auto* loaded = world.GetComponent<Components::TerrainNoiseEffect>(target);
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(std::isnan(loaded->Amplitude));
    EXPECT_EQ(loaded->FeatureSize, std::numeric_limits<float>::infinity());
    EXPECT_EQ(loaded->Lacunarity, -std::numeric_limits<float>::infinity());
    EXPECT_EQ(loaded->Persistence, 0.0f);
    EXPECT_TRUE(std::signbit(loaded->Persistence));

    const Scene::ISceneComponentSchema* transformSchema = Scene::SceneSchemaRegistry::Find("Transform");
    ASSERT_NE(transformSchema, nullptr);
    Components::Transform transform{};
    transform.Position = Mathematics::WorldPosition(std::numeric_limits<double>::infinity(), 1.5,
                                                    -std::numeric_limits<double>::infinity());
    world.AddComponentImmediate(source, transform);
    const json transformRead = Editor::ReadComponentViaSchema(world, source, *transformSchema);
    EXPECT_TRUE(transformRead["position"].is_string()) << transformRead.dump();
    const json transformWire = json::parse(transformRead.dump());
    const std::string transformRefusal =
        Editor::ApplyComponentViaSchema(world, target, "Transform", *transformSchema, transformWire);
    EXPECT_TRUE(transformRefusal.empty()) << transformRefusal;
    const auto* loadedTransform = world.GetComponent<Components::Transform>(target);
    ASSERT_NE(loadedTransform, nullptr);
    EXPECT_EQ(loadedTransform->Position.X, std::numeric_limits<double>::infinity());
    EXPECT_EQ(loadedTransform->Position.Y, 1.5);
    EXPECT_EQ(loadedTransform->Position.Z, -std::numeric_limits<double>::infinity());
}

// Every authored field of a knot, in one list, so a failed comparison prints the field values.
std::vector<float> KnotFields(const Spline::SplineControlPoint& p)
{
    return {p.Position.x,  p.Position.y,  p.Position.z,  p.Radius,     p.TangentIn.x, p.TangentIn.y,
            p.TangentIn.z, p.Roll,        p.TangentOut.x, p.TangentOut.y, p.TangentOut.z, p.Rotation.x,
            p.Rotation.y,  p.Rotation.z,  p.Scale.x,     p.Scale.y,     p.Scale.z};
}

std::vector<std::vector<float>> KnotFields(const std::vector<Spline::SplineControlPoint>& points)
{
    std::vector<std::vector<float>> out;
    for (const Spline::SplineControlPoint& p : points)
        out.push_back(KnotFields(p));
    return out;
}

// set_component on a spline goes through the "Spline" scene schema, the one knot mapping the scene
// file uses. The knots live in the spline service, not in the component bytes.
class SplineComponentWrite : public testing::Test
{
  protected:
    bool m_OwnsService = false;
    SplineECS::SplineHandle m_Handle;
    ECS::World m_World;
    ECS::EntityHandle m_Entity;

    void SetUp() override
    {
        Scene::EnsureBuiltInSchemasRegistered();
        m_OwnsService = !SplineECS::SplineService::IsInitialized();
        if (m_OwnsService)
            SplineECS::SplineService::Initialize();
        m_Handle = SplineECS::SplineService::Get().CreateSpline(Spline::SplineType::CubicBezier, true);
        Spline::SplineData& data = Data();
        data.AddPoint({-4.0f, 2.0f, -8.0f}, 0.25f);
        data.AddPoint({7.0f, 5.0f, 3.0f}, 0.75f);
        data.AddPoint({1.0f, 0.0f, 9.5f}, 1.5f);
        for (std::size_t knot = 0; knot < data.Points.size(); ++knot)
        {
            const float factor = static_cast<float>(knot + 1);
            Spline::SplineControlPoint& point = data.Points[knot];
            point.TangentIn = {-1.0f * factor, 2.0f, 0.3f * factor};
            point.TangentOut = {4.0f, -5.0f * factor, 0.6f};
            point.Roll = 0.5f * factor;
            point.Rotation = {10.0f, 20.0f * factor, 30.0f};
            point.Scale = {1.0f, 2.0f, 3.0f * factor};
        }
        Components::SplineComponent component;
        component.SplineDataIndex = m_Handle.Index();
        component.SplineDataGeneration = m_Handle.Generation();
        component.DefaultRadius = 2.5f;
        m_Entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Entity, component);
    }

    void TearDown() override
    {
        SplineECS::SplineService::Get().DestroySpline(m_Handle);
        if (m_OwnsService)
            SplineECS::SplineService::Shutdown();
    }

    Spline::SplineData& Data() { return *SplineECS::SplineService::Get().GetSplineData(m_Handle); }

    const Scene::ISceneComponentSchema& Schema() { return *Scene::SceneSchemaRegistry::Find("Spline"); }

    void ExpectSplineAsBefore(const std::vector<Spline::SplineControlPoint>& knots)
    {
        EXPECT_EQ(KnotFields(Data().Points), KnotFields(knots));
        EXPECT_EQ(Data().Type, Spline::SplineType::CubicBezier);
        EXPECT_TRUE(Data().Closed);
        EXPECT_FLOAT_EQ(m_World.GetComponent<Components::SplineComponent>(m_Entity)->DefaultRadius, 2.5f);
    }
};

TEST_F(SplineComponentWrite, TheSplineNamesMatchInAnyCase)
{
    EXPECT_TRUE(Editor::IsSplineComponentName("SplineComponent"));
    EXPECT_TRUE(Editor::IsSplineComponentName("splinecomponent"));
    EXPECT_TRUE(Editor::IsSplineComponentName("Spline"));
    EXPECT_FALSE(Editor::IsSplineComponentName("SplineWall"));
    EXPECT_FALSE(Editor::IsSplineComponentName("Terrain"));
}

// "Spline" is the schema's token, not a component name: it resolves through the type the schema owns,
// so a write under it takes `enabled` as the enable tag and its change event names the component.
TEST_F(SplineComponentWrite, TheSchemaTokenResolvesToTheSplineComponentType)
{
    const ECS::ComponentTypeId spline = ECS::GetComponentTypeId<Components::SplineComponent>();

    EXPECT_EQ(Editor::ResolveComponentTypeIdByName("Spline"), spline);
    EXPECT_EQ(Editor::ResolveComponentTypeIdByName("spline"), spline);
    EXPECT_EQ(Editor::ResolveComponentTypeIdByName("NoSuchComponent"), ECS::ComponentTypeId{0});
}

// A name of the debug port means what it means in a scene file.
TEST(SchemaComponentApplyTests, ANameOfTwoGameComponentsResolvesOnlyAsAFullName)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId combat = game.AddComponent("ApplyCombat::ApplyHealth").Id();
    EXPECT_EQ(Editor::ResolveComponentTypeIdByName("ApplyHealth"), combat);
    const ECS::ComponentTypeId vehicles = game.AddComponent("ApplyVehicles::ApplyHealth").Id();
    EXPECT_EQ(Editor::ResolveComponentTypeIdByName("ApplyHealth"), ECS::ComponentTypeId{0});
    EXPECT_EQ(Editor::ResolveComponentTypeIdByName("ApplyCombat::ApplyHealth"), combat);
    EXPECT_EQ(Editor::ResolveComponentTypeIdByName("ApplyVehicles::ApplyHealth"), vehicles);

    (void)game.AddComponent("ApplyCombat::PhysicsBody");
    EXPECT_EQ(Editor::ResolveComponentTypeIdByName("PhysicsBody"), ECS::GetComponentTypeId<Components::PhysicsBody>());
}

// get_entity_components gives each component a key of its own, and set_component takes that key back.
TEST(SchemaComponentApplyTests, TheKeyOfAComponentLeadsBackToIt)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const TestUtils::ScopedGameModule game;
    const TestUtils::ScopedGameModule scripts(ECS::kManagedModuleId);
    const struct
    {
        const char* RegisteredName;
        const char* Key;
        ECS::ComponentTypeId Type;
    } components[] = {
        {"KeyCombat::KeyHealth", "KeyCombat::KeyHealth", game.AddComponent("KeyCombat::KeyHealth").Id()},
        {"KeyVehicles::KeyHealth", "KeyVehicles::KeyHealth", game.AddComponent("KeyVehicles::KeyHealth").Id()},
        {"KeyCombat::KeyArmor", "KeyArmor", game.AddComponent("KeyCombat::KeyArmor").Id()},
        {"KeyGame::Camera", "KeyGame::Camera", game.AddComponent("KeyGame::Camera").Id()},
        {"KeyScripts.Combat.KeyShield", "KeyScripts.Combat.KeyShield",
         scripts.AddComponent("KeyScripts.Combat.KeyShield").Id()},
        {"GameEngine::Components::Camera", "Camera", ECS::GetComponentTypeId<Components::Camera>()},
        {"GameEngine::Components::PhysicsBody", "PhysicsBody", ECS::GetComponentTypeId<Components::PhysicsBody>()},
    };
    for (const auto& component : components)
    {
        EXPECT_EQ(Editor::DebugPortComponentName(component.Type, component.RegisteredName), component.Key);
        EXPECT_EQ(Editor::ResolveComponentTypeIdByName(component.Key), component.Type) << component.Key;
    }
}

// A knot's Bezier tangents land as written, and no other knot field changes.
TEST_F(SplineComponentWrite, ATangentWriteLandsAndLeavesEveryOtherKnotFieldAsItWas)
{
    std::vector<Spline::SplineControlPoint> expected = Data().Points;
    expected[1].TangentIn = {1.5f, -2.0f, 0.25f};
    expected[1].TangentOut = {-3.0f, 4.0f, 0.1f};

    const std::string refusal = Editor::ApplySplineComponentValues(
        m_World, m_Entity, {{"point1.tangentIn", {1.5, -2.0, 0.25}}, {"point1.tangentOut", {{"x", -3}, {"y", 4}, {"z", 0.1}}}});

    EXPECT_TRUE(refusal.empty()) << refusal;
    ExpectSplineAsBefore(expected);
}

// get_entity_components prints a spline with ReadComponentViaSchema; that print written back
// changes nothing, and it carries the tangents.
TEST_F(SplineComponentWrite, AReadWrittenBackChangesNothing)
{
    const std::vector<Spline::SplineControlPoint> before = Data().Points;
    const json read = Editor::ReadComponentViaSchema(m_World, m_Entity, Schema());
    ASSERT_TRUE(read.contains("point2.tangentOut")) << read.dump();

    const std::string refusal = Editor::ApplySplineComponentValues(m_World, m_Entity, read);

    EXPECT_TRUE(refusal.empty()) << refusal;
    ExpectSplineAsBefore(before);
    EXPECT_EQ(Editor::ReadComponentViaSchema(m_World, m_Entity, Schema()), read);
}

TEST_F(SplineComponentWrite, AWriteOfDefaultRadiusAloneKeepsTheKnotsTypeAndClosed)
{
    const std::vector<Spline::SplineControlPoint> before = Data().Points;

    const std::string refusal = Editor::ApplySplineComponentValues(m_World, m_Entity, {{"defaultRadius", 4.0}});

    EXPECT_TRUE(refusal.empty()) << refusal;
    EXPECT_EQ(KnotFields(Data().Points), KnotFields(before));
    EXPECT_EQ(Data().Type, Spline::SplineType::CubicBezier);
    EXPECT_TRUE(Data().Closed);
    EXPECT_FLOAT_EQ(m_World.GetComponent<Components::SplineComponent>(m_Entity)->DefaultRadius, 4.0f);
}

// Keys apply in name order. The third is a text where a number belongs: it is refused, not thrown,
// and the keys before it (closed, a tangent) and the knot list that the refused key grew to five
// are put back.
TEST_F(SplineComponentWrite, ARefusedThirdKeyLeavesTheKnotsTypeAndClosedAsTheyWere)
{
    const std::vector<Spline::SplineControlPoint> before = Data().Points;
    std::string refusal;

    EXPECT_NO_THROW(refusal = Editor::ApplySplineComponentValues(
                        m_World, m_Entity,
                        {{"closed", false}, {"point0.tangentIn", {9, 9, 9}}, {"point4.radius", "wide"}}));

    EXPECT_NE(refusal.find("SplineComponent.point4.radius"), std::string::npos) << refusal;
    ExpectSplineAsBefore(before);
}

TEST_F(SplineComponentWrite, AnUnknownKeyIsRefusedAndChangesNothing)
{
    const std::vector<Spline::SplineControlPoint> before = Data().Points;

    const std::string refusal =
        Editor::ApplySplineComponentValues(m_World, m_Entity, {{"closed", false}, {"point0.handle", {1, 2, 3}}});

    EXPECT_EQ(refusal, "SplineComponent.point0.handle: " + Scene::UnknownFieldMessage("Spline", "point0.handle"));
    ExpectSplineAsBefore(before);
}

} // namespace
