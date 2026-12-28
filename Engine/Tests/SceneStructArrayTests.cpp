// A C array of a reflected struct in a scene file.
//
// A fixed-capacity table of small records (a recipe's override list, say) is written one line per
// sub-field of each element that differs from the struct's defaults, keyed
// "<Field><index>.<SubField>", through the sub-field's own codec. An untouched table writes no line
// at all, and a filled one comes back slot-exact — the same contract the AssetGuid pools keep.

#include <gtest/gtest.h>

#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/SceneKeys.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Reflection.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

enum class SceneStructArrayProbeKind : std::uint8_t
{
    None = 0,
    Open = 1,
    Pinned = 2,
};

struct SceneStructArrayProbeEntry
{
    std::uint32_t Point = 0;
    std::uint16_t Ordinal = 0;
    SceneStructArrayProbeKind Kind = SceneStructArrayProbeKind::None;
    std::uint8_t Slot = 0;

    bool operator==(const SceneStructArrayProbeEntry&) const = default;
};
GE_REFLECT(SceneStructArrayProbeEntry, Point, Ordinal, Kind, Slot);

inline constexpr std::uint32_t kSceneStructArrayProbeCapacity = 4;

struct SceneStructArrayProbe
{
    std::uint32_t Seed = 3;
    SceneStructArrayProbeEntry Entries[kSceneStructArrayProbeCapacity];
};
GE_REFLECT(SceneStructArrayProbe, Seed, Entries);

// A table whose owner defaults one element away from the element struct's own default: the
// reader starts a component from the owner's default bytes, so that is what "unchanged" means.
struct SceneStructArrayOwnerDefaultProbe
{
    SceneStructArrayProbeEntry Entries[2] = {{}, {11u, 0u, SceneStructArrayProbeKind::Open, 0u}};
};
GE_REFLECT(SceneStructArrayOwnerDefaultProbe, Entries);

// A table inside a table.
struct SceneStructArrayLeaf
{
    std::uint32_t A = 0;
    std::uint32_t B = 0;

    bool operator==(const SceneStructArrayLeaf&) const = default;
};
GE_REFLECT(SceneStructArrayLeaf, A, B);

struct SceneStructArrayBranch
{
    std::uint32_t Id = 0;
    SceneStructArrayLeaf Leaves[2];
};
GE_REFLECT(SceneStructArrayBranch, Id, Leaves);

struct SceneStructArrayTree
{
    SceneStructArrayBranch Branches[2];
};
GE_REFLECT(SceneStructArrayTree, Branches);

// Array fields whose names differ only by a number at the end.
struct SceneStructArrayNumbered
{
    SceneStructArrayLeaf Layer[4];
    SceneStructArrayLeaf Layer0[2];
    SceneStructArrayLeaf Layer2[3];
    SceneStructArrayLeaf Layer10[2];
};
GE_REFLECT(SceneStructArrayNumbered, Layer, Layer0, Layer2, Layer10);

// Slot is hidden (EnsureProbesRegistered), so a save writes "Slot20.A" for Slot2 only.
struct SceneStructArrayHiddenSlots
{
    SceneStructArrayLeaf Slot[30];
    SceneStructArrayLeaf Slot2[2];
};
GE_REFLECT(SceneStructArrayHiddenSlots, Slot, Slot2);

// "Layer20.A" is the key of an element of Layer and of one of Layer2. Layer3 has elements of another struct.
struct SceneStructArrayTwoReadings
{
    SceneStructArrayLeaf Layer[32];
    SceneStructArrayLeaf Layer2[13];
    SceneStructArrayProbeEntry Layer3[2];
};
GE_REFLECT(SceneStructArrayTwoReadings, Layer, Layer2, Layer3);

// Parts is hidden in the elements of Layer (EnsureProbesRegistered) and saved in those of Layer2, so a save writes
// "Layer20.Parts0.A" for Layer2[0] only.
struct SceneStructArrayHiddenParts
{
    std::uint32_t Id = 0;
    SceneStructArrayLeaf Parts[2];
};
GE_REFLECT(SceneStructArrayHiddenParts, Id, Parts);

struct SceneStructArraySavedParts
{
    SceneStructArrayLeaf Parts[2];
};
GE_REFLECT(SceneStructArraySavedParts, Parts);

struct SceneStructArrayMixedParts
{
    SceneStructArrayHiddenParts Layer[32];
    SceneStructArraySavedParts Layer2[2];
};
GE_REFLECT(SceneStructArrayMixedParts, Layer, Layer2);

// Two components with one name in two namespaces: a scene line names both.
namespace SceneStructArrayFirst
{
struct SceneSharedTable
{
    std::uint32_t Seed = 0;
};
} // namespace SceneStructArrayFirst
GE_REFLECT(SceneStructArrayFirst::SceneSharedTable, Seed);

namespace SceneStructArraySecond
{
struct SceneSharedTable
{
    std::uint32_t Seed = 0;
    SceneStructArrayLeaf Leaves[2];
};
} // namespace SceneStructArraySecond
GE_REFLECT(SceneStructArraySecond::SceneSharedTable, Seed, Leaves);

namespace
{

constexpr ECS::EnumNameValue kProbeKindNames[] = {
    {"None", 0},
    {"Open", 1},
    {"Pinned", 2},
};

// Registers one reflected probe type's field table and default bytes, and a scene schema for it
// when it is a component the scenes carry.
template <class T>
void RegisterProbe(const char* sceneName, bool addable)
{
    const auto type = ECS::GetComponentTypeId<T>();
    ECS::ComponentFieldRegistry::Register(type, ECS::Reflection<T>::Fields, ECS::ComponentTypeName<T>());
    const T defaults{};
    ECS::ComponentFactory::RegisterDefaultBytes(type, &defaults, sizeof(defaults), addable);
    if (sceneName)
        Scene::SceneSchemaRegistry::Register(std::make_unique<Scene::ReflectionSceneSchema>(type, sceneName));
}

// The registries are process-wide, so the probes join them once.
void EnsureProbesRegistered()
{
    static const bool registered = []
    {
        RegisterProbe<SceneStructArrayOwnerDefaultProbe>("SceneStructArrayOwnerDefaultProbe", true);
        RegisterProbe<SceneStructArrayLeaf>(nullptr, false);
        RegisterProbe<SceneStructArrayBranch>(nullptr, false);
        RegisterProbe<SceneStructArrayTree>("SceneStructArrayTree", true);
        RegisterProbe<SceneStructArrayNumbered>("SceneStructArrayNumbered", true);
        RegisterProbe<SceneStructArrayTwoReadings>("SceneStructArrayTwoReadings", true);
        RegisterProbe<SceneStructArrayHiddenSlots>("SceneStructArrayHiddenSlots", true);
        ECS::ComponentFieldRegistry::SetFieldFlags(ECS::GetComponentTypeId<SceneStructArrayHiddenSlots>(), "Slot",
                                                   ECS::FieldFlags::Hidden);
        RegisterProbe<SceneStructArrayHiddenParts>(nullptr, false);
        ECS::ComponentFieldRegistry::SetFieldFlags(ECS::GetComponentTypeId<SceneStructArrayHiddenParts>(), "Parts",
                                                   ECS::FieldFlags::Hidden);
        RegisterProbe<SceneStructArraySavedParts>(nullptr, false);
        RegisterProbe<SceneStructArrayMixedParts>("SceneStructArrayMixedParts", true);
        RegisterProbe<SceneStructArrayFirst::SceneSharedTable>(nullptr, true);
        RegisterProbe<SceneStructArraySecond::SceneSharedTable>(nullptr, true);
        const auto entryType = ECS::GetComponentTypeId<SceneStructArrayProbeEntry>();
        ECS::ComponentFieldRegistry::Register(entryType, ECS::Reflection<SceneStructArrayProbeEntry>::Fields,
                                              ECS::ComponentTypeName<SceneStructArrayProbeEntry>());
        const SceneStructArrayProbeEntry entryDefaults{};
        ECS::ComponentFactory::RegisterDefaultBytes(entryType, &entryDefaults, sizeof(entryDefaults), false);
        ECS::ComponentFieldRegistry::SetFieldEnum(entryType, "Kind", kProbeKindNames);

        const auto probeType = ECS::GetComponentTypeId<SceneStructArrayProbe>();
        ECS::ComponentFieldRegistry::Register(probeType, ECS::Reflection<SceneStructArrayProbe>::Fields,
                                              ECS::ComponentTypeName<SceneStructArrayProbe>());
        const SceneStructArrayProbe probeDefaults{};
        ECS::ComponentFactory::RegisterDefaultBytes(probeType, &probeDefaults, sizeof(probeDefaults), true);
        Scene::SceneSchemaRegistry::Register(
            std::make_unique<Scene::ReflectionSceneSchema>(probeType, "SceneStructArrayProbe"));
        return true;
    }();
    ASSERT_TRUE(registered);
}

class SceneStructArray : public testing::Test
{
  protected:
    std::filesystem::path directory;

    void SetUp() override
    {
        EnsureProbesRegistered();
        directory = std::filesystem::temp_directory_path() /
                    ("SceneStructArrayTests_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(directory);
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    static std::string ReadText(const std::filesystem::path& path)
    {
        std::ifstream file(path);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    static std::string EntityBlock(const std::string& text)
    {
        const std::size_t at = text.find("[entity");
        return at == std::string::npos ? std::string() : text.substr(at);
    }

    static void WriteText(const std::filesystem::path& path, const std::string& text)
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << text;
    }

    template <class T>
    static T OnlyComponent(ECS::World& world)
    {
        T result{};
        int count = 0;
        world.Query<ECS::Read<T>>().Each(
            [&](const T& value)
            {
                result = value;
                ++count;
            });
        EXPECT_EQ(count, 1);
        return result;
    }

    // Saves `probe` alone and returns the file's text.
    std::string SaveProbe(const SceneStructArrayProbe& probe, const std::filesystem::path& path)
    {
        ECS::World source;
        source.Create(probe);
        EXPECT_TRUE(Scene::WriteSceneFile(source, path));
        return ReadText(path);
    }
};

TEST_F(SceneStructArray, ReflectionNamesTheElementStructOfAStructArrayOnly)
{
    const auto fields = ECS::GetReflectedFields<SceneStructArrayProbe>();
    ASSERT_EQ(fields.size(), 2u);
    EXPECT_EQ(fields[0].ElementStruct, 0u) << "a scalar names no element struct";
    EXPECT_EQ(fields[1].ElementStruct, ECS::GetComponentTypeId<SceneStructArrayProbeEntry>());
    for (const ECS::FieldInfo& field : ECS::GetReflectedFields<SceneStructArrayProbeEntry>())
        EXPECT_EQ(field.ElementStruct, 0u) << field.Name;
}

// The struct of every array field of a reflected type: the element structs reflection names.
std::set<ECS::ComponentTypeId> ArrayElementStructs()
{
    std::set<ECS::ComponentTypeId> elements;
    for (const ECS::ComponentTypeId owner : ECS::ComponentFactory::DefaultByteTypes())
        for (const ECS::FieldInfo& field : ECS::ComponentFieldRegistry::Get(owner))
            if (field.ElementStruct != 0)
                elements.insert(field.ElementStruct);
    return elements;
}

// An element struct lives only in its owner, and the ECS has no handler for it. Add Component does not
// offer it, the factory adds it to no entity, and Create says so. Reflection names no struct that a field
// holds by value or that a hand-registered owner holds: those four are named here.
TEST_F(SceneStructArray, TheFactoryOffersAndAddsNoElementStruct)
{
    std::set<ECS::ComponentTypeId> elements = ArrayElementStructs();
    for (const char* name : {"SkyScalarCubicBezier", "SkyScalarDayKeys", "SkyVec3DayKeys", "TerrainSurfaceRule"})
    {
        const ECS::ComponentTypeId type = ECS::ComponentFieldRegistry::FindByName(name);
        ASSERT_NE(type, 0u) << name << " is not reflected";
        elements.insert(type);
    }
    const std::vector<ECS::ComponentTypeId> addable = ECS::ComponentFactory::RegisteredTypes();
    for (const ECS::ComponentTypeId type : elements)
    {
        const std::string_view name = ECS::ComponentFieldRegistry::GetCanonicalName(type);
        EXPECT_EQ(std::find(addable.begin(), addable.end(), type), addable.end()) << name << " is offered in Add Component";
        ECS::World world;
        const ECS::EntityHandle entity = world.CreateEntity();
        EXPECT_FALSE(ECS::ComponentFactory::Create(world, entity, type)) << name;
        EXPECT_FALSE(world.HasComponent(entity, type)) << name;
    }
}

TEST_F(SceneStructArray, FilledElementsRoundTripSlotExactAndDefaultElementsWriteNoLine)
{
    SceneStructArrayProbe authored{};
    authored.Seed = 9;
    authored.Entries[1] = {7u, 2u, SceneStructArrayProbeKind::Pinned, 5u};
    authored.Entries[3] = {12u, 0u, SceneStructArrayProbeKind::Open, 0u};
    const auto path = directory / "struct_array.scene";
    const std::string text = SaveProbe(authored, path);

    EXPECT_NE(text.find("SceneStructArrayProbe.Entries1.Point = 7"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneStructArrayProbe.Entries1.Ordinal = 2"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneStructArrayProbe.Entries1.Kind = Pinned"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneStructArrayProbe.Entries1.Slot = 5"), std::string::npos) << text;
    // Every sub-field of a written element is written, zeros included, so the element loads the
    // same whatever the struct's defaults become.
    EXPECT_NE(text.find("SceneStructArrayProbe.Entries3.Ordinal = 0"), std::string::npos) << text;
    EXPECT_EQ(text.find("Entries0."), std::string::npos) << "a default element wrote a line:\n" << text;
    EXPECT_EQ(text.find("Entries2."), std::string::npos) << "a default element wrote a line:\n" << text;

    for (int pass = 0; pass < 2; ++pass)
    {
        ECS::World loaded;
        Scene::SceneReadOptions options;
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path, options);
        const Scene::SceneDegradation& degradation = readResult.Degradation;
        ASSERT_TRUE(readResult) << readResult.Error->message;
        EXPECT_TRUE(degradation.skips.empty());
        const SceneStructArrayProbe actual = OnlyComponent<SceneStructArrayProbe>(loaded);
        EXPECT_EQ(actual.Seed, authored.Seed);
        for (std::uint32_t i = 0; i < kSceneStructArrayProbeCapacity; ++i)
            EXPECT_EQ(actual.Entries[i], authored.Entries[i]) << "element " << i;
        ASSERT_TRUE(Scene::WriteSceneFile(loaded, path));
        // The entity block, not the whole file: the scene header's spacing is the
        // writer's business and not what this test is about.
        EXPECT_EQ(EntityBlock(ReadText(path)), EntityBlock(text)) << "a resave changed the entity";
    }
}

TEST_F(SceneStructArray, UntouchedTableWritesNothing)
{
    SceneStructArrayProbe authored{};
    authored.Seed = 11; // something to save
    const std::string text = SaveProbe(authored, directory / "untouched.scene");
    EXPECT_NE(text.find("SceneStructArrayProbe.Seed = 11"), std::string::npos) << text;
    EXPECT_EQ(text.find("Entries"), std::string::npos) << text;
}

TEST_F(SceneStructArray, OutOfRangeIndexAndUnknownSubFieldAreSkippedWithoutTouchingOtherElements)
{
    SceneStructArrayProbe authored{};
    authored.Entries[0] = {4u, 1u, SceneStructArrayProbeKind::Open, 0u};
    authored.Entries[1] = {6u, 0u, SceneStructArrayProbeKind::Open, 0u};
    const auto path = directory / "skips.scene";
    std::string text = SaveProbe(authored, path);

    // Element 1's point is retargeted past the capacity; element 1's slot is renamed to a
    // sub-field the struct does not have.
    const std::string pointLine = "SceneStructArrayProbe.Entries1.Point = 6";
    const std::string slotLine = "SceneStructArrayProbe.Entries1.Slot = 0";
    ASSERT_NE(text.find(pointLine), std::string::npos) << text;
    ASSERT_NE(text.find(slotLine), std::string::npos) << text;
    text.replace(text.find(pointLine), pointLine.size(), "SceneStructArrayProbe.Entries9.Point = 6");
    text.replace(text.find(slotLine), slotLine.size(), "SceneStructArrayProbe.Entries1.Width = 3");
    WriteText(path, text);

    ECS::World loaded;
    const auto readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const SceneStructArrayProbe actual = OnlyComponent<SceneStructArrayProbe>(loaded);
    EXPECT_EQ(actual.Entries[0], authored.Entries[0]);
    EXPECT_EQ(actual.Entries[1].Point, 0u) << "the out-of-range line landed on a real element";
    EXPECT_EQ(actual.Entries[1].Kind, SceneStructArrayProbeKind::Open);
    for (std::uint32_t i = 2; i < kSceneStructArrayProbeCapacity; ++i)
        EXPECT_EQ(actual.Entries[i], SceneStructArrayProbeEntry{}) << "element " << i;
}

TEST_F(SceneStructArray, MalformedSubFieldValueIsReportedAsADegradedLoad)
{
    SceneStructArrayProbe authored{};
    authored.Entries[2] = {8u, 3u, SceneStructArrayProbeKind::Pinned, 1u};
    const auto path = directory / "malformed.scene";
    std::string text = SaveProbe(authored, path);
    const std::string ordinalLine = "SceneStructArrayProbe.Entries2.Ordinal = 3";
    ASSERT_NE(text.find(ordinalLine), std::string::npos) << text;
    text.replace(text.find(ordinalLine), ordinalLine.size(),
                 "SceneStructArrayProbe.Entries2.Ordinal = three");
    WriteText(path, text);

    ECS::World loaded;
    Scene::SceneReadOptions options;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path, options);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(degradation.IsDegraded()) << "a malformed element value loaded silently";
}

// An element is written when it differs from what the owning component's default holds there,
// not from its struct's default: the reader starts from the owner's default, so an element
// authored back to its struct's default in a slot the owner defaults otherwise must be written,
// and an untouched element that equals the owner's default must not be.
TEST_F(SceneStructArray, ElementsAreComparedWithTheOwnersDefaultNotTheirStructs)
{
    SceneStructArrayOwnerDefaultProbe authored{};
    authored.Entries[1] = SceneStructArrayProbeEntry{};
    const auto path = directory / "owner_default.scene";
    ECS::World source;
    source.Create(authored);
    ASSERT_TRUE(Scene::WriteSceneFile(source, path));
    const std::string text = ReadText(path);
    EXPECT_NE(text.find("SceneStructArrayOwnerDefaultProbe.Entries1.Point = 0"), std::string::npos) << text;
    EXPECT_EQ(text.find("Entries0."), std::string::npos)
        << "an element equal to the owner's default wrote a line:\n" << text;

    ECS::World loaded;
    const auto readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    int count = 0;
    loaded.Query<ECS::Read<SceneStructArrayOwnerDefaultProbe>>().Each(
        [&](const SceneStructArrayOwnerDefaultProbe& value)
        {
            ++count;
            EXPECT_EQ(value.Entries[0], authored.Entries[0]);
            EXPECT_EQ(value.Entries[1], authored.Entries[1]) << "the authored element loaded back as the owner's default";
        });
    EXPECT_EQ(count, 1);

    // The untouched owner default writes nothing at all.
    ECS::World untouched;
    untouched.Create(SceneStructArrayOwnerDefaultProbe{});
    ASSERT_TRUE(Scene::WriteSceneFile(untouched, path));
    EXPECT_EQ(ReadText(path).find("SceneStructArrayOwnerDefaultProbe.Entries"), std::string::npos) << ReadText(path);
}

// A table inside a table nests its keys one "<Field><index>." per level, and round-trips.
TEST_F(SceneStructArray, ATableInsideATableRoundTrips)
{
    SceneStructArrayTree authored{};
    authored.Branches[1].Id = 3;
    authored.Branches[1].Leaves[1] = {4u, 9u};
    const auto path = directory / "nested.scene";
    ECS::World source;
    source.Create(authored);
    ASSERT_TRUE(Scene::WriteSceneFile(source, path));
    const std::string text = ReadText(path);
    EXPECT_NE(text.find("SceneStructArrayTree.Branches1.Id = 3"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneStructArrayTree.Branches1.Leaves1.A = 4"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneStructArrayTree.Branches1.Leaves1.B = 9"), std::string::npos) << text;
    EXPECT_EQ(text.find("Branches1.Leaves0."), std::string::npos) << text;
    EXPECT_EQ(text.find("Branches0."), std::string::npos) << text;

    ECS::World loaded;
    Scene::SceneReadOptions options;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path, options);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(degradation.skips.empty());
    int count = 0;
    loaded.Query<ECS::Read<SceneStructArrayTree>>().Each(
        [&](const SceneStructArrayTree& value)
        {
            ++count;
            EXPECT_EQ(value.Branches[1].Id, 3u);
            EXPECT_EQ(value.Branches[1].Leaves[1], (SceneStructArrayLeaf{4u, 9u}));
            EXPECT_EQ(value.Branches[1].Leaves[0], SceneStructArrayLeaf{});
            EXPECT_EQ(value.Branches[0].Id, 0u);
        });
    EXPECT_EQ(count, 1);
}

// The digits at the end of a key are of the index and can be of the name too: "Layer20.A" is element 0 of Layer2. A
// save writes no zero before an index, so "Layer01.A" is element 1 of Layer0.
TEST_F(SceneStructArray, ArraysWhoseNamesDifferByANumberRoundTrip)
{
    SceneStructArrayNumbered authored{};
    authored.Layer[0] = {1u, 2u};
    authored.Layer[2] = {3u, 4u};
    authored.Layer0[1] = {11u, 12u};
    authored.Layer2[0] = {5u, 6u};
    authored.Layer2[2] = {7u, 8u};
    authored.Layer10[1] = {9u, 10u};
    ECS::World source;
    source.Create(authored);
    const auto path = directory / "numbered.scene";
    std::vector<std::string> logLines;
    {
        const TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
        ASSERT_TRUE(Scene::WriteSceneFile(source, path));
    }
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "a save writes the line"), 0u) << logLines.front();
    const std::string text = ReadText(path);
    EXPECT_NE(text.find("SceneStructArrayNumbered.Layer20.A = 5"), std::string::npos) << text;

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty()) << readResult.Degradation.skips.front().message;
    const auto actual = OnlyComponent<SceneStructArrayNumbered>(loaded);
    EXPECT_TRUE(std::ranges::equal(actual.Layer, authored.Layer));
    EXPECT_TRUE(std::ranges::equal(actual.Layer0, authored.Layer0));
    EXPECT_TRUE(std::ranges::equal(actual.Layer2, authored.Layer2));
    EXPECT_TRUE(std::ranges::equal(actual.Layer10, authored.Layer10));
}

// An array that a save leaves out takes no line of a saved one, also not the line of an element that the saved one had
// before: Slot25 is no element of Slot2 now.
TEST_F(SceneStructArray, AHiddenArrayTakesNoLineOfASavedOne)
{
    SceneStructArrayHiddenSlots authored{};
    authored.Slot2[0] = {1u, 2u};
    ECS::World source;
    source.Create(authored);
    const auto path = directory / "hidden_slots.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(source, path));
    std::string text = ReadText(path);
    const std::string savedLine = "SceneStructArrayHiddenSlots.Slot20.A = 1\n";
    ASSERT_NE(text.find(savedLine), std::string::npos) << text;
    text.insert(text.find(savedLine), "SceneStructArrayHiddenSlots.Slot25.A = 9\n");
    WriteText(path, text);

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto actual = OnlyComponent<SceneStructArrayHiddenSlots>(loaded);
    EXPECT_EQ(actual.Slot2[0], authored.Slot2[0]);
    EXPECT_EQ(actual.Slot[20], SceneStructArrayLeaf{});
    EXPECT_EQ(actual.Slot[25], SceneStructArrayLeaf{});
    const auto& skips = readResult.Degradation.skips;
    ASSERT_EQ(skips.size(), 1u);
    EXPECT_EQ(skips.front().field, "Slot25.A");
}

// The elements of two outer arrays have an inner array of one name, and only one of the two is saved. The line is of
// the saved one, so the save warns of nothing and the load reads it.
TEST_F(SceneStructArray, AHiddenArrayInAnElementTakesNoLineOfASavedOneInAnotherArray)
{
    SceneStructArrayMixedParts authored{};
    authored.Layer2[0].Parts[0] = {3u, 4u};
    ECS::World source;
    source.Create(authored);
    const auto path = directory / "mixed_parts.scene";
    std::vector<std::string> logLines;
    {
        const TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
        ASSERT_TRUE(Scene::WriteSceneFile(source, path));
    }
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "a save writes the line"), 0u);
    const std::string text = ReadText(path);
    ASSERT_NE(text.find("SceneStructArrayMixedParts.Layer20.Parts0.A = 3"), std::string::npos) << text;

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto actual = OnlyComponent<SceneStructArrayMixedParts>(loaded);
    EXPECT_EQ(actual.Layer2[0].Parts[0], authored.Layer2[0].Parts[0]);
    EXPECT_EQ(actual.Layer[20].Parts[0], SceneStructArrayLeaf{});
    EXPECT_TRUE(readResult.Degradation.skips.empty());
}

// The number of elements and the fields of an element tell two arrays with one key apart. When they do not, the save
// warns once, the load gives the value to neither array, and it says so.
TEST_F(SceneStructArray, AKeyOfTwoElementsIsRefusedOnlyWhenNothingTellsThemApart)
{
    SceneStructArrayTwoReadings authored{};
    authored.Layer[3] = {1u, 1u};
    authored.Layer[30] = {2u, 2u};  // Layer3 has no field A
    authored.Layer[20] = {6u, 6u};
    authored.Layer2[0] = {3u, 3u};  // Layer[20] has the same key
    authored.Layer2[12] = {4u, 4u}; // Layer has no element 212
    authored.Layer3[0] = {5u, 1u, SceneStructArrayProbeKind::Open, 6u}; // Layer has no field Point
    ECS::World source;
    source.Create(authored);
    const auto path = directory / "two_readings.scene";
    std::vector<std::string> logLines;
    {
        const TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
        ASSERT_TRUE(Scene::WriteSceneFile(source, path));
        ASSERT_TRUE(Scene::WriteSceneFile(source, path));
    }
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "a save writes the line"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "Layer20.A' for Layer[20].A and for Layer2[0].A"), 1u);

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto actual = OnlyComponent<SceneStructArrayTwoReadings>(loaded);
    EXPECT_EQ(actual.Layer[3], authored.Layer[3]);
    EXPECT_EQ(actual.Layer[30], authored.Layer[30]);
    EXPECT_EQ(actual.Layer2[12], authored.Layer2[12]);
    EXPECT_EQ(actual.Layer3[0], authored.Layer3[0]);
    EXPECT_EQ(actual.Layer[20], SceneStructArrayLeaf{}) << "a line for two values was read";
    EXPECT_EQ(actual.Layer2[0], SceneStructArrayLeaf{});
    const auto& skips = readResult.Degradation.skips;
    ASSERT_EQ(skips.size(), 2u);
    EXPECT_NE(skips.front().message.find("Layer[20].A and for Layer2[0].A"), std::string::npos)
        << skips.front().message;
    EXPECT_FALSE(skips.front().preserved) << "a save writes no line for an element with its default values";
}

// Adds the key of each line that a save can write for `fields`, in lower case.
void AddSceneKeys(std::span<const ECS::FieldInfo> fields, const std::string& prefix, std::vector<std::string>& keys)
{
    for (const ECS::FieldInfo& field : fields)
    {
        if (ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::Transient) ||
            ECS::HasAnyFlag(field.Flags, ECS::FieldFlags::Hidden))
            continue;
        const std::string key = prefix + ToLowerAscii(field.Name);
        const std::uint32_t count = ECS::CountElementsWithKeys(field);
        if (count == 0)
            keys.push_back(key);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            if (field.ElementStruct == 0)
                keys.push_back(key + std::to_string(index));
            else
                AddSceneKeys(ECS::ComponentFieldRegistry::Get(field.ElementStruct), key + std::to_string(index) + ".",
                             keys);
        }
    }
}

// A load refuses a line that can be for two values, so no component of the engine can have such fields. The probes of
// this program have them on purpose.
TEST_F(SceneStructArray, NoEngineComponentHasOneKeyForTwoValues)
{
    int walked = 0;
    for (const ECS::ComponentTypeId type : ECS::ComponentFactory::DefaultByteTypes())
    {
        if (ECS::ComponentFieldRegistry::GetCanonicalName(type).starts_with("SceneArray") ||
            ECS::ComponentFieldRegistry::GetCanonicalName(type).starts_with("SceneStructArray"))
            continue;
        ++walked;
        std::vector<std::string> keys;
        AddSceneKeys(ECS::ComponentFieldRegistry::Get(type), {}, keys);
        std::ranges::sort(keys);
        const auto twice = std::ranges::adjacent_find(keys);
        if (twice != keys.end())
            ADD_FAILURE() << ECS::ComponentFieldRegistry::GetCanonicalName(type) << " has two values for " << *twice;
    }
    EXPECT_GT(walked, 0);
    RecordProperty("ComponentTypes", walked);
}

// The entity has the second one of two components with one short name. A refused line of an array element is compared
// with the element of that component: it stays after a write beside the element, and goes with a write to the element.
TEST_F(SceneStructArray, ARefusedElementLineStaysWithItsOwnComponentOfTwoWithOneShortName)
{
    using SharedTable = SceneStructArraySecond::SceneSharedTable;
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, SharedTable{0u, {{5u, 0u}, {}}});
    ECS::PreservedField line;
    line.Component = "SceneSharedTable";
    line.Field = "Leaves0.A";
    line.RawText = "oops";
    line.TypeId = ECS::GetComponentTypeId<SharedTable>();
    Scene::KeepUnappliedLine(world, entity, line);

    world.GetComponentForWrite<SharedTable>(entity)->Seed = 9u;
    const auto path = directory / "shared.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, path));
    std::string text = ReadText(path);
    EXPECT_NE(text.find("SceneSharedTable.Leaves0.A = oops"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneSharedTable.Seed = 9"), std::string::npos) << text;

    world.GetComponentForWrite<SharedTable>(entity)->Leaves[0].A = 6u;
    ASSERT_TRUE(Scene::WriteSceneFile(world, path));
    text = ReadText(path);
    EXPECT_NE(text.find("SceneSharedTable.Leaves0.A = 6"), std::string::npos) << text;
}

} // namespace
