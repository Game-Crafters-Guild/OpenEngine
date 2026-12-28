// A C array of a scalar, vector or color kind in a scene file is one line, its elements in order in
// brackets, each in its kind's own form. A load reads the line only when it holds the declared number
// of elements; any other count is a line of the load report, and the field keeps its default.

#include <gtest/gtest.h>

#include "Components/AssetRef.h"
#include "Components/MathReflectionTraits.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/SceneKeys.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Reflection.h"
#include "ECS/UnresolvedComponentStore.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Scene/FieldSerializerRegistry.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

struct SceneArrayFieldProbe
{
    std::uint32_t Seed = 3;
    float Weights[4] = {};
    std::int32_t Lanes[3] = {};
    bool Flags[2] = {};
    Mathematics::Vector3 Points[2] = {};
    std::uint16_t Tail = 7;
};
GE_REFLECT(SceneArrayFieldProbe, Seed, Weights, Lanes, Flags, Points, Tail);

// A component whose every field is an array.
struct SceneArrayOnlyProbe
{
    float Gains[3] = {1.0f, 1.0f, 1.0f};
};
GE_REFLECT(SceneArrayOnlyProbe, Gains);

// A struct with no reflection: a field of it has no scene form.
struct SceneArrayOpaqueValue
{
    std::uint32_t A = 0;
};

struct SceneArrayOpaqueProbe
{
    std::uint32_t Count = 1;
    SceneArrayOpaqueValue Blob{};
};
GE_REFLECT(SceneArrayOpaqueProbe, Count, Blob);

// An element of a struct array that holds an array of its own.
struct SceneArrayFieldEntry
{
    std::uint32_t Id = 0;
    float Scale[2] = {};
};
GE_REFLECT(SceneArrayFieldEntry, Id, Scale);

struct SceneArrayFieldTable
{
    SceneArrayFieldEntry Entries[2];
};
GE_REFLECT(SceneArrayFieldTable, Entries);

// An asset reference two struct arrays deep.
struct SceneArrayAssetPart
{
    Components::ModelRef Mesh;
};
GE_REFLECT(SceneArrayAssetPart, Mesh);

struct SceneArrayAssetRow
{
    SceneArrayAssetPart Parts[2];
};
GE_REFLECT(SceneArrayAssetRow, Parts);

struct SceneArrayAssetTable
{
    SceneArrayAssetRow Rows[2];
};
GE_REFLECT(SceneArrayAssetTable, Rows);

// "Pool2" is the key of an element of Pool and the name of another array. "Pool20" is an element of that array.
struct SceneArrayNumberedPools
{
    Components::ModelRef Pool2[2];
    Components::ModelRef Pool[3];
};
GE_REFLECT(SceneArrayNumberedPools, Pool2, Pool);

// "Prop1" is the key of an element of Prop and of a field with one asset.
struct SceneArrayPoolAndField
{
    Components::ModelRef Prop[2];
    Components::ModelRef Prop1;
};
GE_REFLECT(SceneArrayPoolAndField, Prop, Prop1);

// "Spare1" is the key of an element of Spare and of a number.
struct SceneArrayPoolAndNumber
{
    Components::ModelRef Spare[2];
    float Spare1 = 0.0f;
};
GE_REFLECT(SceneArrayPoolAndNumber, Spare, Spare1);

// "Bin2" is the key of an element of Bin and the name of a field that no save writes.
struct SceneArrayPoolAndOpaque
{
    Components::ModelRef Bin[3];
    SceneArrayOpaqueValue Bin2{};
};
GE_REFLECT(SceneArrayPoolAndOpaque, Bin, Bin2);

// Sixteen floats that reflect as a 4x4 matrix, a kind with no scene form.
struct SceneArrayMatrix
{
    float Values[16] = {};
};

template <>
struct GameEngine::ECS::FieldTypeTraits<SceneArrayMatrix>
{
    static constexpr GameEngine::ECS::FieldTypeId kType = GameEngine::ECS::FieldTypeId::Mat4;
};

struct SceneArrayPoolAndMatrix
{
    Components::ModelRef Bin[3];
    SceneArrayMatrix Bin2{};
};
GE_REFLECT(SceneArrayPoolAndMatrix, Bin, Bin2);

// The registration hides Bin2.
struct SceneArrayPoolAndHidden
{
    Components::ModelRef Bin[3];
    float Bin2 = 0.0f;
};
GE_REFLECT(SceneArrayPoolAndHidden, Bin, Bin2);

namespace
{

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
        RegisterProbe<SceneArrayFieldProbe>("SceneArrayFieldProbe", true);
        RegisterProbe<SceneArrayOnlyProbe>("SceneArrayOnlyProbe", true);
        RegisterProbe<SceneArrayOpaqueProbe>("SceneArrayOpaqueProbe", true);
        RegisterProbe<SceneArrayFieldEntry>(nullptr, false);
        RegisterProbe<SceneArrayFieldTable>("SceneArrayFieldTable", true);
        RegisterProbe<SceneArrayAssetPart>(nullptr, false);
        RegisterProbe<SceneArrayAssetRow>(nullptr, false);
        RegisterProbe<SceneArrayAssetTable>("SceneArrayAssetTable", true);
        RegisterProbe<SceneArrayNumberedPools>("SceneArrayNumberedPools", true);
        RegisterProbe<SceneArrayPoolAndField>("SceneArrayPoolAndField", true);
        RegisterProbe<SceneArrayPoolAndNumber>("SceneArrayPoolAndNumber", true);
        RegisterProbe<SceneArrayPoolAndOpaque>("SceneArrayPoolAndOpaque", true);
        RegisterProbe<SceneArrayPoolAndMatrix>("SceneArrayPoolAndMatrix", true);
        RegisterProbe<SceneArrayPoolAndHidden>("SceneArrayPoolAndHidden", true);
        ECS::ComponentFieldRegistry::SetFieldFlags(ECS::GetComponentTypeId<SceneArrayPoolAndHidden>(), "Bin2",
                                                   ECS::FieldFlags::Hidden);
        return true;
    }();
    ASSERT_TRUE(registered);
}

class SceneArrayField : public testing::Test
{
  protected:
    std::filesystem::path directory;

    void SetUp() override
    {
        EnsureProbesRegistered();
        directory = std::filesystem::temp_directory_path() /
                    ("SceneArrayFieldTests_" +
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

    // Saves `component` alone on one entity and returns the file's text.
    template <class T>
    static std::string SaveAlone(const T& component, const std::filesystem::path& path)
    {
        ECS::World source;
        source.Create(component);
        EXPECT_TRUE(Scene::WriteSceneFile(source, path));
        return ReadText(path);
    }

    // The one T of `world`, and a failure when it holds none or more than one.
    template <class T>
    static T OnlyOne(ECS::World& world)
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

    // Saves an asset in Bin[2] of the component T, whose scene name is `component`, and loads it again.
    template <class T>
    void ExpectBin2RoundTrips(const std::string& component)
    {
        SCOPED_TRACE(component);
        T authored{};
        authored.Bin[2] = Components::ModelRef(GUID::Generate());
        const auto path = directory / (component + ".scene");
        const std::string text = SaveAlone(authored, path);
        ASSERT_NE(text.find(component + ".Bin2 = "), std::string::npos) << text;

        ECS::World loaded;
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
        ASSERT_TRUE(readResult) << readResult.Error->message;
        EXPECT_EQ(OnlyOne<T>(loaded).Bin[2].ToGuid(), authored.Bin[2].ToGuid());
    }

    // `key` is the line of element 2 of `array`, and no load could read it. It goes with a write to that element.
    template <class T>
    void ExpectAWriteEndsTheRefusedLine(Components::ModelRef (T::*array)[3], const std::string& component,
                                        const std::string& key)
    {
        SCOPED_TRACE(component);
        ECS::World world;
        const ECS::EntityHandle entity = world.CreateEntity();
        T value{};
        (value.*array)[2] = Components::ModelRef(GUID::Generate());
        world.AddComponentImmediate(entity, value);
        ECS::PreservedField line;
        line.Component = component;
        line.Field = key;
        line.RawText = "oops";
        line.TypeId = ECS::GetComponentTypeId<T>();
        Scene::KeepUnappliedLine(world, entity, line);
        const auto path = directory / (component + "_refused.scene");
        ASSERT_TRUE(Scene::WriteSceneFile(world, path));
        std::string text = ReadText(path);
        ASSERT_NE(text.find(component + "." + key + " = oops"), std::string::npos) << text;

        const GUID chosen = GUID::Generate();
        (world.GetComponentForWrite<T>(entity)->*array)[2] = Components::ModelRef(chosen);
        ASSERT_TRUE(Scene::WriteSceneFile(world, path));
        text = ReadText(path);
        EXPECT_NE(text.find(chosen.ToString()), std::string::npos) << text;
        EXPECT_EQ(text.find("oops"), std::string::npos) << text;
    }

    static void ReplaceLine(std::string& text, const std::string& line, const std::string& replacement)
    {
        const std::size_t at = text.find(line);
        ASSERT_NE(at, std::string::npos) << text;
        text.replace(at, line.size(), replacement);
    }
};

SceneArrayFieldProbe AuthoredProbe()
{
    SceneArrayFieldProbe probe{};
    probe.Seed = 9;
    probe.Weights[0] = 0.5f;
    probe.Weights[1] = 1.0f;
    probe.Weights[2] = 2.0f;
    probe.Weights[3] = -3.0f;
    probe.Lanes[0] = -4;
    probe.Lanes[2] = 12;
    probe.Flags[1] = true;
    probe.Points[0] = Mathematics::Vector3(1.0f, 2.0f, 3.0f);
    probe.Points[1] = Mathematics::Vector3(4.0f, 5.0f, 6.5f);
    probe.Tail = 21;
    return probe;
}

TEST_F(SceneArrayField, ArraysAreWrittenAsOneListAndReadBackByTheirDeclaredSize)
{
    const SceneArrayFieldProbe authored = AuthoredProbe();
    const auto path = directory / "arrays.scene";
    const std::string text = SaveAlone(authored, path);

    EXPECT_NE(text.find("SceneArrayFieldProbe.Weights = [0.5, 1, 2, -3]"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneArrayFieldProbe.Lanes = [-4, 0, 12]"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneArrayFieldProbe.Flags = [false, true]"), std::string::npos) << text;
    EXPECT_NE(text.find("SceneArrayFieldProbe.Points = [(1, 2, 3), (4, 5, 6.5)]"), std::string::npos) << text;

    for (int pass = 0; pass < 2; ++pass)
    {
        ECS::World loaded;
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
        ASSERT_TRUE(readResult) << readResult.Error->message;
        EXPECT_TRUE(readResult.Degradation.skips.empty());
        const SceneArrayFieldProbe actual = OnlyOne<SceneArrayFieldProbe>(loaded);
        EXPECT_EQ(actual.Seed, authored.Seed);
        for (int i = 0; i < 4; ++i)
            EXPECT_EQ(actual.Weights[i], authored.Weights[i]) << "Weights " << i;
        for (int i = 0; i < 3; ++i)
            EXPECT_EQ(actual.Lanes[i], authored.Lanes[i]) << "Lanes " << i;
        for (int i = 0; i < 2; ++i)
        {
            EXPECT_EQ(actual.Flags[i], authored.Flags[i]) << "Flags " << i;
            EXPECT_EQ(actual.Points[i].x, authored.Points[i].x) << "Points " << i;
            EXPECT_EQ(actual.Points[i].y, authored.Points[i].y) << "Points " << i;
            EXPECT_EQ(actual.Points[i].z, authored.Points[i].z) << "Points " << i;
        }
        EXPECT_EQ(actual.Tail, authored.Tail);
        ASSERT_TRUE(Scene::WriteSceneFile(loaded, path));
        EXPECT_EQ(EntityBlock(ReadText(path)), EntityBlock(text)) << "a resave changed the entity";
    }
}

TEST_F(SceneArrayField, AComponentThatHoldsOnlyArraysStaysOnItsEntity)
{
    SceneArrayOnlyProbe authored{};
    authored.Gains[0] = 0.25f;
    authored.Gains[1] = 2.0f;
    authored.Gains[2] = 4.0f;
    const auto path = directory / "only_arrays.scene";
    const std::string text = SaveAlone(authored, path);
    EXPECT_NE(text.find("SceneArrayOnlyProbe.Gains = [0.25, 2, 4]"), std::string::npos) << text;

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const SceneArrayOnlyProbe actual = OnlyOne<SceneArrayOnlyProbe>(loaded);
    EXPECT_EQ(actual.Gains[0], 0.25f);
    EXPECT_EQ(actual.Gains[1], 2.0f);
    EXPECT_EQ(actual.Gains[2], 4.0f);
}

// A list with fewer or more elements than the field holds is refused: the load report names the
// line and the count, the field keeps its default, nothing past the field changes, and a save
// writes the authored line back as it was.
TEST_F(SceneArrayField, AListWhoseCountDiffersFromTheDeclaredSizeIsALineOfTheLoadReport)
{
    const auto path = directory / "counts.scene";
    std::string text = SaveAlone(AuthoredProbe(), path);
    const std::string shortLine = "SceneArrayFieldProbe.Weights = [1, 2, 3]";
    const std::string longLine = "SceneArrayFieldProbe.Lanes = [1, 2, 3, 4, 5]";
    ReplaceLine(text, "SceneArrayFieldProbe.Weights = [0.5, 1, 2, -3]", shortLine);
    ReplaceLine(text, "SceneArrayFieldProbe.Lanes = [-4, 0, 12]", longLine);
    WriteText(path, text);

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 2u);
    for (const Scene::SceneDegradation::Skip& skip : degradation.skips)
    {
        EXPECT_EQ(skip.component, "SceneArrayFieldProbe");
        EXPECT_TRUE(skip.preserved) << skip.field << ": the authored line is not kept for the save";
        if (skip.field == "Weights")
            EXPECT_NE(skip.message.find("3 values, and the field holds 4"), std::string::npos) << skip.message;
        else
            EXPECT_NE(skip.message.find("5 values, and the field holds 3"), std::string::npos) << skip.message;
    }

    const SceneArrayFieldProbe actual = OnlyOne<SceneArrayFieldProbe>(loaded);
    for (int i = 0; i < 4; ++i)
        EXPECT_EQ(actual.Weights[i], 0.0f) << "Weights " << i;
    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(actual.Lanes[i], 0) << "Lanes " << i;
    EXPECT_EQ(actual.Flags[1], true) << "the field after the long list changed";
    EXPECT_EQ(actual.Tail, 21);

    ASSERT_TRUE(Scene::WriteSceneFile(loaded, path));
    const std::string resaved = ReadText(path);
    EXPECT_NE(resaved.find(shortLine), std::string::npos) << resaved;
    EXPECT_NE(resaved.find(longLine), std::string::npos) << resaved;
}

// A list of the declared count with one element that does not read as its type is refused as a
// whole: the load report names the element's position, and the line is kept for the save.
TEST_F(SceneArrayField, AListWithAnElementThatDoesNotReadIsALineOfTheLoadReport)
{
    const auto path = directory / "element.scene";
    std::string text = SaveAlone(AuthoredProbe(), path);
    const std::string badLine = "SceneArrayFieldProbe.Weights = [0.5, 1, true, -3]";
    ReplaceLine(text, "SceneArrayFieldProbe.Weights = [0.5, 1, 2, -3]", badLine);
    WriteText(path, text);

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    const Scene::SceneDegradation::Skip& skip = degradation.skips[0];
    EXPECT_EQ(skip.component, "SceneArrayFieldProbe");
    EXPECT_EQ(skip.field, "Weights");
    EXPECT_TRUE(skip.preserved) << "the authored line is not kept for the save";
    EXPECT_NE(skip.message.find("value 3 of the list"), std::string::npos) << skip.message;

    const SceneArrayFieldProbe actual = OnlyOne<SceneArrayFieldProbe>(loaded);
    for (int i = 0; i < 4; ++i)
        EXPECT_EQ(actual.Weights[i], 0.0f) << "Weights " << i;
    EXPECT_EQ(actual.Lanes[0], -4) << "the field after the refused list changed";
    EXPECT_EQ(actual.Lanes[2], 12) << "the field after the refused list changed";

    ASSERT_TRUE(Scene::WriteSceneFile(loaded, path));
    const std::string resaved = ReadText(path);
    EXPECT_NE(resaved.find(badLine), std::string::npos) << resaved;
}

TEST_F(SceneArrayField, AFieldWithNoSceneFormIsReportedOnceByName)
{
    std::vector<std::string> logLines;
    TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
    Logger::Log::Warning("SceneArrayField capture self test");
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(logLines, "SceneArrayField capture self test"), 1u)
        << "the capture is not receiving engine warnings";

    SceneArrayOpaqueProbe authored{};
    authored.Count = 5;
    const std::string first = SaveAlone(authored, directory / "opaque_1.scene");
    const std::string second = SaveAlone(authored, directory / "opaque_2.scene");
    Logger::Log::Flush();
    EXPECT_NE(first.find("SceneArrayOpaqueProbe.Count = 5"), std::string::npos) << first;
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "'SceneArrayOpaqueProbe.Blob'"), 1u)
        << "the field with no scene form is not reported once";
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "is not saved"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "is a value of a type with no reflected fields"), 1u)
        << "the warning does not name the kind of the field in plain words";
}

// An array inside an element of a struct array takes the same list form under the element's key.
TEST_F(SceneArrayField, AnArrayInsideAStructArrayElementRoundTrips)
{
    SceneArrayFieldTable authored{};
    authored.Entries[1].Id = 4;
    authored.Entries[1].Scale[0] = 0.5f;
    authored.Entries[1].Scale[1] = 3.0f;
    const auto path = directory / "element_arrays.scene";
    const std::string text = SaveAlone(authored, path);
    EXPECT_NE(text.find("SceneArrayFieldTable.Entries1.Scale = [0.5, 3]"), std::string::npos) << text;
    EXPECT_EQ(text.find("Entries0."), std::string::npos) << "a default element wrote a line:\n" << text;

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty());
    const SceneArrayFieldTable actual = OnlyOne<SceneArrayFieldTable>(loaded);
    EXPECT_EQ(actual.Entries[1].Id, 4u);
    EXPECT_EQ(actual.Entries[1].Scale[0], 0.5f);
    EXPECT_EQ(actual.Entries[1].Scale[1], 3.0f);
}

// The visitor names a reference inside a struct array by the key of its line, so a line with that key and "0" clears it.
TEST_F(SceneArrayField, AnAssetInsideAStructArrayElementIsVisitedByTheKeyThatClearsIt)
{
    const auto type = ECS::GetComponentTypeId<SceneArrayAssetTable>();
    EXPECT_TRUE(Scene::HoldsAssetField(type));
    EXPECT_FALSE(Scene::HoldsAssetField(ECS::GetComponentTypeId<SceneArrayFieldTable>()));

    SceneArrayAssetTable table{};
    const GUID first = GUID::Generate();
    const GUID second = GUID::Generate();
    table.Rows[0].Parts[1].Mesh = Components::ModelRef(first);
    table.Rows[1].Parts[0].Mesh = Components::ModelRef(second);
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, table);

    const Scene::ReflectionSceneSchema schema(type, "SceneArrayAssetTable");
    std::vector<std::pair<std::string, GUID>> visited;
    const auto visit = [&visited](const GUID& guid, AssetType assetType, std::string_view, std::string_view key) {
        EXPECT_EQ(assetType, AssetType::Model);
        visited.emplace_back(key, guid);
    };
    schema.EnumerateAssetReferences(world, entity, visit);
    EXPECT_EQ(visited, (std::vector<std::pair<std::string, GUID>>{{"Rows0.Parts1.Mesh", first}, {"Rows1.Parts0.Mesh", second}}));

    for (const auto& reference : visited)
    {
        std::string error;
        EXPECT_TRUE(schema.ApplyProperty(world, entity, Scene::SceneReadContext{}, reference.first, "0", &error)) << error;
    }
    visited.clear();
    schema.EnumerateAssetReferences(world, entity, visit);
    EXPECT_TRUE(visited.empty());
}

// An array of assets has no line under its own name, so "Pool2" is element 2 of Pool also when an array is named Pool2.
TEST_F(SceneArrayField, AssetArraysWhoseNamesDifferByANumberRoundTrip)
{
    SceneArrayNumberedPools authored{};
    authored.Pool2[0] = Components::ModelRef(GUID::Generate());
    authored.Pool2[1] = Components::ModelRef(GUID::Generate());
    authored.Pool[2] = Components::ModelRef(GUID::Generate());
    const auto path = directory / "numbered_pools.scene";
    const std::string text = SaveAlone(authored, path);
    ASSERT_NE(text.find("SceneArrayNumberedPools.Pool20 = "), std::string::npos) << text;
    ASSERT_NE(text.find("SceneArrayNumberedPools.Pool2 = "), std::string::npos) << text;

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto actual = OnlyOne<SceneArrayNumberedPools>(loaded);
    EXPECT_EQ(actual.Pool2[0].ToGuid(), authored.Pool2[0].ToGuid());
    EXPECT_EQ(actual.Pool2[1].ToGuid(), authored.Pool2[1].ToGuid());
    EXPECT_TRUE(actual.Pool[0].ToGuid().IsNull());
    EXPECT_EQ(actual.Pool[2].ToGuid(), authored.Pool[2].ToGuid());
}

// A save writes no line for a field without a scene form or for a hidden one, so the line with its name is of the
// element.
TEST_F(SceneArrayField, AnAssetWhoseKeyIsTheNameOfAFieldWithNoLineRoundTrips)
{
    ExpectBin2RoundTrips<SceneArrayPoolAndOpaque>("SceneArrayPoolAndOpaque");
    ExpectBin2RoundTrips<SceneArrayPoolAndMatrix>("SceneArrayPoolAndMatrix");
    ExpectBin2RoundTrips<SceneArrayPoolAndHidden>("SceneArrayPoolAndHidden");
}

// The bytes of the field that has the name of the line do not tell of a write to the element.
TEST_F(SceneArrayField, AWriteToAnElementEndsItsRefusedLineAlsoWhenAFieldHasThatName)
{
    ExpectAWriteEndsTheRefusedLine(&SceneArrayNumberedPools::Pool, "SceneArrayNumberedPools", "Pool2");
    ExpectAWriteEndsTheRefusedLine(&SceneArrayPoolAndOpaque::Bin, "SceneArrayPoolAndOpaque", "Bin2");
    ExpectAWriteEndsTheRefusedLine(&SceneArrayPoolAndMatrix::Bin, "SceneArrayPoolAndMatrix", "Bin2");
    ExpectAWriteEndsTheRefusedLine(&SceneArrayPoolAndHidden::Bin, "SceneArrayPoolAndHidden", "Bin2");
}

// ECS::HasSceneLines names the kinds that have a codec.
TEST_F(SceneArrayField, AFieldHasALineExactlyWhenItsKindHasACodec)
{
    for (int kind = 0; kind <= static_cast<int>(ECS::FieldTypeId::Text); ++kind)
    {
        const auto type = static_cast<ECS::FieldTypeId>(kind);
        const std::uint32_t elementSize = std::max<std::uint32_t>(ECS::FieldElementSize(type), 1);
        for (const std::uint32_t count : {1u, 2u})
        {
            const ECS::FieldInfo field{"Probe", 0, elementSize * count, type};
            EXPECT_EQ(ECS::HasSceneLines(field), Scene::FieldSerializerRegistry::Resolve(field) != nullptr)
                << ECS::FieldTypeName(type) << ", elements: " << count;
        }
    }
}

// The name of a field with another type decides against an element, so the asset is not read. The save says so once.
TEST_F(SceneArrayField, ASaveWarnsOfALineThatIsTheNameOfAnotherField)
{
    SceneArrayPoolAndNumber authored{};
    authored.Spare[1] = Components::ModelRef(GUID::Generate());
    std::vector<std::string> logLines;
    {
        const TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
        (void)SaveAlone(authored, directory / "pool_and_number_1.scene");
        (void)SaveAlone(authored, directory / "pool_and_number_2.scene");
    }
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "'SceneArrayPoolAndNumber.Spare1' for Spare and for Spare1"), 1u);
}

// One key for an element and for a field with one asset: the load gives the value to neither, and it names both.
TEST_F(SceneArrayField, AKeyOfAnElementAndOfAFieldIsRefused)
{
    const auto type = ECS::GetComponentTypeId<SceneArrayPoolAndField>();
    const Scene::ReflectionSceneSchema schema(type, "SceneArrayPoolAndField");
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, SceneArrayPoolAndField{});
    const std::string value = "[guid=\"" + GUID::Generate().ToString() + "\"]";
    std::string error;
    EXPECT_FALSE(schema.ApplyProperty(world, entity, Scene::SceneReadContext{}, "Prop1", value, &error));
    EXPECT_NE(error.find("Prop1 and for Prop[1]"), std::string::npos) << error;
    EXPECT_TRUE(schema.ApplyProperty(world, entity, Scene::SceneReadContext{}, "Prop0", value, &error)) << error;
}

} // namespace
